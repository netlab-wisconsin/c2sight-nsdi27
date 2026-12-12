/**
 * File: src/experiments/home_interference/hi_dev.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description: see hi_dev.h.  The device actor of the ldir_sf_busy rows.
 */
#include "hi_dev.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "device/avmm.h"
#include "platform/plat_cpu.h"

static double now_s(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---- pure ------------------------------------------------------------------ */

uint32_t hi_dev_times(int k)
{
    return HI_DEV_TIMES_FULL(k);
}

long hi_dev_merge(const uint64_t *cycles, const uint64_t *p1, int nwin,
                  uint32_t min_ops, uint64_t *out_ps, long max)
{
    uint64_t cyc = 0, ops = 0;
    long n = 0;
    for (int i = 0; i < nwin && n < max; i++) {
        cyc += cycles[i];
        ops += p1[i];
        if (ops >= min_ops) {
            out_ps[n++] = cyc * HI_DEV_PS_PER_CYCLE / ops;
            cyc = ops = 0;
        }
    }
    return n;
}

uint64_t hi_dev_block_of(uint64_t fires, uint64_t block)
{
    return block ? fires / block : 0;
}

uint64_t hi_dev_va(const hi_dev_t *d, int port, uint32_t i)
{
    const plat_walk_t *w = port ? &d->w1 : &d->w0;
    int k = port ? d->k1 : d->k0;
    return d->win_va + (plat_walk_addr(w, i & ((1u << k) - 1u), 0) - d->win_pa);
}

long hi_dev_ring_list(const hi_dev_t *d, volatile uint64_t **out, long max)
{
    long n = 1L << d->k1;
    if (n > max) return -1;
    for (long i = 0; i < n; i++)
        out[i] = (volatile uint64_t *)(uintptr_t)hi_dev_va(d, 1, (uint32_t)i);
    return n;
}

/* ---- device ---------------------------------------------------------------- */

int hi_dev_open(hi_dev_t *d, const char *bdf, int poll_cpu, uint64_t samp_max)
{
    uint64_t id = 0, ts = 0;
    if (!d) return -1;
    memset(d, 0, sizeof *d);
    d->poll_cpu = poll_cpu;
    d->walk_acc_ok = -1;
    if (tgen_open(&d->h, bdf) != 0) {
        fprintf(stderr, "[hi_dev] tgen_open(%s) failed\n", bdf);
        return -1;
    }
    d->opened = 1;
    if (tgen_walk_probe(&d->h, &id) != 0) {
        fprintf(stderr, "[hi_dev] REFUSED: TGEN_WALK_ID = 0x%016" PRIx64 " -- no walker in "
                "this bitstream, OR the BAR is not enabled (all-ones reads unpack as 'no "
                "magic'): check `setpci -s %s COMMAND`\n", id, bdf);
        tgen_close(&d->h);
        d->opened = 0;
        return -1;
    }
    (void)avmm_mem_read64(&d->h.mem, TIMESTAMP_OFFSET, &ts);
    d->walk_id = id;
    d->bitstream_ts = ts;
    (void)tgen_walk_disarm(&d->h);
    (void)tgen_pressure_disarm(&d->h);
    d->nmax = samp_max ? samp_max : 1;
    d->samp_ps = calloc((size_t)d->nmax, sizeof *d->samp_ps);
    if (!d->samp_ps) { hi_dev_close(d); return -1; }
    return 0;
}

int hi_dev_window(hi_dev_t *d, const bw_buf_t *win, const plat_addr_map_t *map,
                  int hdm_node)
{
    if (!d || !win || !map) return -1;
    if (win->hp_bytes != BW_HP_1G) {
        fprintf(stderr, "[hi_dev] REFUSED: the window is not a 1 GiB hugepage (page %zu B); "
                "reserve one on the home node: echo 1 | sudo tee "
                "/sys/devices/system/node/node<N>/hugepages/hugepages-1048576kB/nr_hugepages\n",
                win->hp_bytes);
        return -1;
    }
    if (win->nchunks != 1 || win->chunks[0].bytes < (1ULL << 30)) {
        fprintf(stderr, "[hi_dev] REFUSED: the window is %d chunks, first %zu B; a family "
                "needs ONE physically contiguous 1 GiB page\n", win->nchunks,
                win->nchunks ? win->chunks[0].bytes : (size_t)0);
        return -1;
    }
    int in = bw_buf_pa_within_node(win, hdm_node);
    if (in != 0) {
        fprintf(stderr, "[hi_dev] REFUSED: the window %s the HDM node %d's PA ranges "
                "(target_hdm = 0 is driven for every walker address)\n",
                in > 0 ? "is INSIDE" : "cannot be proven outside", hdm_node);
        return -1;
    }
    d->win_pa = win->chunks[0].phys;
    d->win_va = (uint64_t)(uintptr_t)win->chunks[0].virt;
    if (plat_addr_map_rebase(map, d->win_pa, &d->map) != 0) {
        fprintf(stderr, "[hi_dev] REFUSED: the map's high table cannot place window "
                "0x%016" PRIx64 " (a bit above 30 it never saw vary)\n", d->win_pa);
        return -1;
    }
    return 0;
}

int hi_dev_family(hi_dev_t *d, int port, int cha, uint32_t set_mask, uint32_t set_val,
                  int k, FILE *lf)
{
    plat_walk_t *w = port ? &d->w1 : &d->w0;
    int rc = plat_walk_solve_band(&d->map, cha, set_mask, set_val, w);
    if (rc != 0) {
        fprintf(stderr, "[hi_dev] port %d: plat_walk_solve_band(cha %d, mask 0x%x, val 0x%x) "
                "= %d (%s)\n", port, cha, set_mask, set_val, rc,
                rc == -2 ? "CHA unreachable from the pivots" : "map unusable");
        return -1;
    }
    uint32_t bad = 0;
    if (!plat_walk_verify(&d->map, w, &bad)) {
        fprintf(stderr, "[hi_dev] port %d: plat_walk_verify FAILED at i=%u -- solver bug, "
                "NOT going to hardware\n", port, bad);
        return -1;
    }
    if (k < 0 || k > w->m_full || k > PLAT_WALK_MAX_M) {
        fprintf(stderr, "[hi_dev] port %d: wants 2^%d lines but the family has 2^%d "
                "(m_full %d, %d usable)\n", port, k, w->m, w->m_full, w->m);
        return -1;
    }
    if (port) { d->m1_full = w->m_full; d->k1 = k; }
    else      { d->m0_full = w->m_full; d->k0 = k; }
    w->m = k;                          /* the ring is EXACTLY 2^k lines (hi_dev.h) */
    for (int j = k; j < PLAT_WALK_MAX_M; j++) w->basis[j] = 0;
    if (lf) {
        fprintf(lf, "port %d family: cha %d set_mask 0x%x set_val 0x%x, m truncated to %d "
                "(m_full %d, npivot %d)\n", port, cha, set_mask, set_val, k, w->m_full,
                w->npivot);
        plat_walk_print(w, lf);
    }
    return 0;
}

static void fill_cfg(const hi_dev_t *d, int port, tgen_config_t *c, tgen_walk_mode_t mode,
                     uint32_t times)
{
    const plat_walk_t *w = port ? &d->w1 : &d->w0;
    memset(c, 0, sizeof *c);
    c->address = w->base; c->stride = 64; c->is_write = 0;
    c->target_hdm = 0; c->d2h_bypass = 0;
    c->walk.en = 1; c->walk.gray = 0; c->walk.mode = mode; c->walk.m = w->m;
    c->walk.base = w->base;
    memcpy(c->walk.basis, w->basis, sizeof c->walk.basis);
    c->times = times;
    /* PORT 0'S HINT IS A PARAMETER, NOT A CONSTANT (ds §3.4).  RdOwn takes the
     * line in E, the state a host cold read also leaves, so the two
     * `alloc(victim)` lines differ in WHO owns the victim and not also in what
     * state it was in; RdShared is the `cleanevict` control's and the fallback
     * if the DCOH turns out to treat E lines differently. */
    c->cache_hint = port ? (uint8_t)d->hint1 : (uint8_t)d->hint0;
    c->mops = port ? 0.0 : d->p0_mops;
    c->pressure_ops = 0;
}

/* The arena leg's config: w0 / k0 / hint0 / p0_mops through fill_cfg(), then
 * the two things the MODE decides (ds 2026-08-25-device-tracked-driver §3.3).
 * Under serialize the cap is meaningless -- one request in flight -- and a
 * non-zero mops would only make the token bucket a second, slower clock. */
static void fill_arena_cfg(const hi_dev_t *d, tgen_config_t *c)
{
    fill_cfg(d, 0, c, TGEN_WALK_ISSUE, hi_dev_arena_times(d->arena_serialize, d->k0));
    if (d->arena_serialize) c->mops = 0.0;
    c->skip_reset = 1;
}

int hi_dev_shadow(hi_dev_t *d, int port, FILE *lf)
{
    const plat_walk_t *w = port ? &d->w1 : &d->w0;
    int k = port ? d->k1 : d->k0;
    tgen_config_t c; tgen_status_t st = TGEN_STATUS_INVALID; tgen_walk_rb_t rb;
    tgen_batch_result_t res;
    uint32_t n = k == 0 ? 8u : (1u << k) - 1u;
    int ok = 1;

    /* FREE: the whole ring minus one, so the digest discriminates (§A.8) */
    fill_cfg(d, port, &c, TGEN_WALK_SHADOW_FREE, n);
    c.cache_hint = TGEN_HINT_RD_NC; c.mops = 0.0;
    (void)tgen_set_mode(&d->h, 0);
    if (tgen_run(&d->h, &c, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
        if (lf) fprintf(lf, "G12 port %d shadow_free: launch/status %s\n", port, tgen_status_str(st));
        ok = 0;
    }
    memset(&rb, 0, sizeof rb);
    (void)tgen_walk_readback(&d->h, 1, &rb);      /* the family ran through BANK 1 */
    uint64_t g = plat_walk_acc(w, n, 0), ga = plat_walk_addr(w, n - 1, 0);
    int fok = ok && rb.cnt == n && rb.acc == g && rb.addr_rb == ga
              && rb.en == 1 && rb.gray == 0 && rb.m == w->m && rb.mode == TGEN_WALK_SHADOW_FREE;
    if (lf) fprintf(lf, "G12 port %d shadow_free n=%u cnt=%u acc=%016" PRIx64 " golden=%016" PRIx64
                    " xor=%016" PRIx64 " addr_rb=%" PRIx64 " golden_addr=%" PRIx64
                    " latched en=%d gray=%d m=%d mode=%d -> %s\n",
                    port, n, rb.cnt, rb.acc, g, rb.acc ^ g, rb.addr_rb, ga,
                    rb.en, rb.gray, rb.m, rb.mode, fok ? "ok" : "MISMATCH");
    ok = fok;

    /* STEP: the first 32 addresses, one by one */
    fill_cfg(d, port, &c, TGEN_WALK_SHADOW_STEP, 32);
    c.cache_hint = TGEN_HINT_RD_NC; c.mops = 0.0;
    int sok = 1;
    if (tgen_reset(&d->h) || tgen_check_ready(&d->h) || tgen_dual_launch(&d->h, &c, NULL, 0) != 0) {
        if (lf) fprintf(lf, "G12 port %d shadow_step: launch failed\n", port);
        sok = 0;
    }
    for (uint32_t i = 0; sok && i < 32; i++) {
        uint64_t a = 0, want = plat_walk_addr(w, i, 0);
        if (tgen_walk_step(&d->h, 1, i + 1, &a, 1000) != 0) {
            if (lf) fprintf(lf, "G12 port %d shadow_step %u: timed out\n", port, i);
            sok = 0; break;
        }
        if (a != want) {
            if (lf) fprintf(lf, "G12 port %d shadow_step %u: hw 0x%" PRIx64 " golden 0x%" PRIx64
                            " xor 0x%" PRIx64 " (the xor names the wrong K_j)\n", port, i, a, want, a ^ want);
            sok = 0; break;
        }
    }
    memset(&res, 0, sizeof res);
    (void)tgen_wait_batch(&d->h, &res);
    if (sok && res.p1.req_counter != 32) {
        if (lf) fprintf(lf, "G12 port %d shadow_step: req_counter %u != 32\n", port, res.p1.req_counter);
        sok = 0;
    }
    if (lf) fprintf(lf, "G12 port %d shadow_step 32 -> %s\n", port, sok ? "ok" : "MISMATCH");
    (void)tgen_walk_disarm(&d->h);
    return (ok && sok) ? 0 : -1;
}

/* ---- one phase: the poll thread ------------------------------------------- */

static void *hi_dev_fn(void *arg)
{
    hi_dev_t *d = arg;
    tgen_handle_t *h = &d->h;
    int idx[3];
    uint64_t prev[3], s[3];
    uint64_t *wc = NULL, *wp = NULL;
    int nwin = 0;
    const int wmax = 1 << 20;
    uint64_t cum_p1 = 0, cum_p0 = 0, cur = 0, cur0 = 0, ndrop = 0;
    uint64_t p0_at_open = 0;
    double   t_open = 0.0;
    double   t_p0_last = 0.0;
    int win_open = 0;
    tgen_config_t c1, c0;
    int rc = -1;
    char why[200];
    const int p1_on = d->p1_on;

    plat_cpu_freq_pin(d->poll_cpu);
    if (plat_cpu_pin_and_ramp(d->poll_cpu) == 0) d->pin_err = 1;
    idx[0] = TGEN_BSTAT_BAT_CYCLES;
    idx[1] = tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
    idx[2] = tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
    wc = calloc((size_t)wmax, sizeof *wc);
    wp = calloc((size_t)wmax, sizeof *wp);
    if (!wc || !wp) goto out;

    d->nsamp = d->ndrop = d->p1_ops = d->late_blocks = d->final_block = 0;
    d->press_late_blocks = 0;
    d->p0_ops_win = 0; d->p0_win_s = 0.0; d->p0_busy_s = 0.0;
    d->nwin = d->jumps2 = d->win_max_ops = 0; d->win_max_s = 0.0;
    d->buf_full = d->ran_out = 0;
    d->walk_acc_ok = -1;
    d->hw_acc1 = d->golden_acc1 = 0;
    atomic_store_explicit(&d->p0_ops, 0, memory_order_release);
    if (d->cur_block)  atomic_store_explicit(d->cur_block,  0, memory_order_release);
    if (d->cur0_block) atomic_store_explicit(d->cur0_block, 0, memory_order_release);

    if (!p1_on && !d->p0_on) {
        fprintf(stderr, "[hi_dev] refused before launch: neither port is armed\n");
        goto out;
    }
    /* THE ARENA GOES TO THE LEG ITS PORT NAMES (ds 2026-08-25-device-tracked-
     * driver §3.3): port 0 is v2.1's leg, port 1 is the leg every TRACKED run
     * so far used (host_ws_knee, sf_evict_ack, dcoh_geometry). */
    const int ap    = d->arena_port;
    const int amode = d->arena_serialize ? (int)TGEN_MODE_SERIALIZE
                                         : (int)TGEN_MODE_PRESSURE;
    if (d->p0_on && (ap < 0 || ap > 1)) {
        fprintf(stderr, "[hi_dev] refused before launch: arena_port %d (0 or 1)\n", ap);
        goto out;
    }
    if (d->p0_on && ap == 1 && p1_on) {
        fprintf(stderr, "[hi_dev] refused before launch: the arena on port 1 "
                "while the ring is on port 1 -- a host probe row only\n");
        goto out;
    }
    if (p1_on) {
        fill_cfg(d, 1, &c1, TGEN_WALK_ISSUE, hi_dev_times(d->k1));
        c1.skip_reset = 1;
    }
    if (d->p0_on) fill_arena_cfg(d, &c0);
    if ((p1_on && tgen_walk_validate(&c1, TGEN_MODE_SERIALIZE, why, sizeof why) != 0) ||
        (d->p0_on && tgen_walk_validate(&c0, (uint32_t)amode, why, sizeof why) != 0)) {
        fprintf(stderr, "[hi_dev] refused before launch: %s\n", why);
        goto out;
    }
    if (tgen_reset(h) || tgen_check_ready(h) || tgen_set_mode(h, 0) || tgen_bstat_arm(h)) {
        fprintf(stderr, "[hi_dev] could not reach idle / arm bstat before launch\n");
        goto out;
    }
    d->t_cmd = now_s();
    /* PORT-0-ONLY passes @c1 = NULL, the mirror of the long-standing @c0 = NULL
     * rule (traffic_generator.h).  Whether the RTL starts a half-armed batch is
     * a hardware fact: tests/smoke/tgen_p0_only_test answers it. */
    const tgen_config_t *leg1 = p1_on ? &c1 : (d->p0_on && ap == 1) ? &c0 : NULL;
    const int            m1   = p1_on ? (int)TGEN_MODE_SERIALIZE : amode;
    const tgen_config_t *leg0 = (d->p0_on && ap == 0) ? &c0 : NULL;
    if (tgen_dual_launch_modes(h, leg1, m1, leg0, amode, 0) != 0) {
        fprintf(stderr, "[hi_dev] dual launch failed\n");
        goto out;
    }
    if (tgen_bstat_sample(h, idx, 3, prev, HI_DEV_SAMPLE_TMO_MS) != 0) goto stop;
    d->t0 = d->t_cmd + d->warmup_s;
    const double tend = d->t0 + d->dur_s;

    double tprev = now_s();
    for (;;) {
        double t = now_s();
        if (t >= tend) break;
        if (tgen_bstat_sample(h, idx, 3, s, HI_DEV_SAMPLE_TMO_MS) != 0) goto stop;
        uint64_t dc = s[0] - prev[0], d1 = s[1] - prev[1], d0 = s[2] - prev[2];
        /* idx[1] is port 1's AR fires, idx[2] port 0's; the ARENA's are
         * whichever leg it was launched on.  cum_p1 stays the RING's count and
         * is only read under p1_on, which arena_port = 1 excludes. */
        uint64_t da = ap ? d1 : d0;
        memcpy(prev, s, sizeof prev);
        cum_p1 += d1; cum_p0 += da;
        /* WHEN PORT 0 WAS LAST SEEN ISSUING (hi_dev.h, @p0_busy_s).  Tracked
         * on every sample, not only inside the window, so a leg that runs out
         * during the warm-up is described too. */
        if (da) t_p0_last = t;
        d->nwin++;
        if (d1 > d->win_max_ops) d->win_max_ops = d1;
        { double tn = now_s(); if (tn - tprev > d->win_max_s) d->win_max_s = tn - tprev; tprev = tn; }
        atomic_store_explicit(&d->p0_ops, cum_p0, memory_order_release);
        /* PORT 0'S OWN CURSOR (ds §3.3), published for `fwd.dev`'s pressure
         * holder.  Same contract as port 1's: counted, monotone across laps,
         * never taken modulo -- hi_ahead_admit() and the late-block test both
         * depend on that.  G15 is G2's test on this pool. */
        if (d->arena_block) {
            uint64_t nb0 = hi_dev_block_of(cum_p0, d->arena_block);
            if (nb0 != cur0) {
                cur0 = nb0;
                if (d->cur0_block)
                    atomic_store_explicit(d->cur0_block, cur0, memory_order_release);
                if (d->press_holder
                    && hi_interf_done_block_now(d->press_holder) < cur0)
                    d->press_late_blocks++;                                  /* G15 */
            }
        }
        /* THE CURSOR IS COUNTED, monotone across laps (hi_list_walk_pass) */
        uint64_t nb = hi_dev_block_of(cum_p1, d->ring_block);
        if (nb != cur) {
            if (nb >= cur + 2) d->jumps2++;
            cur = nb;
            if (d->cur_block) atomic_store_explicit(d->cur_block, cur, memory_order_release);
            if (d->holder && hi_interf_done_block_now(d->holder) < cur) d->late_blocks++;   /* G2 */
        }
        if (t < d->t0) { ndrop += d1; continue; }
        /* G14's denominator is port 0's rate INSIDE the window, not over the
         * whole phase: the warm-up runs at whatever rate the ladder was still
         * settling to, and dividing by that would move the ratio the gate
         * judges. */
        if (!win_open) { win_open = 1; p0_at_open = cum_p0; t_open = t; }
        /* PORT-0-ONLY has no ring, no cursor and no latency samples: the probe
         * on those rows is a host thread and this object is only the load. */
        if (!p1_on) continue;
        if (cur == 0) { ndrop += d1; continue; }   /* lap-0 block 0 is never swept */
        if (nwin < wmax) { wc[nwin] = dc; wp[nwin] = d1; nwin++; }
        else d->buf_full = 1;
    }
    rc = 0;
stop:
    d->t1 = now_s();
    d->stopping = 1;
    if (tgen_cmd(h, TGEN_CMD_STOP_BOTH) != 0) rc = -1;
    memset(&d->res, 0, sizeof d->res);
    (void)tgen_wait_batch_timeout(h, &d->res, 5000);      /* -1 for STOPPED is the normal outcome */
    if (p1_on
        && !(d->res.p1.status == TGEN_STATUS_STOPPED
             || d->res.p1.status == TGEN_STATUS_SUCCESS)) {
        fprintf(stderr, "[hi_dev] port 1 ended %s\n", tgen_status_str(d->res.p1.status));
        rc = -1;
    }
    const tgen_status_t ast = ap ? d->res.p1.status : d->res.p0.status;
    if (d->p0_on
        && !(ast == TGEN_STATUS_STOPPED || ast == TGEN_STATUS_SUCCESS)) {
        fprintf(stderr, "[hi_dev] arena (port %d, %s) ended %s\n", ap,
                d->arena_serialize ? "serialize" : "pressure", tgen_status_str(ast));
        rc = -1;
    }
    /* A serialize arena has a finite TIMES and STOPS BY ITSELF (~2 s); the
     * caller's G20 decides whether that happened inside the window. */
    d->arena_ran_out = d->p0_on && ast == TGEN_STATUS_SUCCESS;
    d->ran_out = p1_on && (d->res.p1.status == TGEN_STATUS_SUCCESS);
    d->p1_ops = p1_on ? d->res.p1.req_counter : 0;
    /* G12 second half (port 1): cnt == req_counter mod 2^24 always; ACC only on-model */
    if (p1_on) {
        tgen_walk_rb_t rb;
        if (tgen_walk_readback(h, 1, &rb) == 0) {
            uint32_t r = d->res.p1.req_counter;
            d->hw_acc1 = rb.acc;
            if (rb.cnt != (r & TGEN_WALK_STATUS_CNT_MASK)) d->walk_acc_ok = 0;
            else if (r < HI_DEV_CNT_LIMIT && (r % 128) != 0) {
                d->golden_acc1 = plat_walk_acc(&d->w1, r, 0);
                d->walk_acc_ok = (rb.acc == d->golden_acc1);
            } else d->walk_acc_ok = -1;
        } else d->walk_acc_ok = 0;
    }
    if (d->p0_on) {
        tgen_walk_rb_t rb0;
        uint32_t r0 = ap ? d->res.p1.req_counter : d->res.p0.req_counter;
        if (tgen_walk_readback(h, ap, &rb0) == 0) {
            /* MEASURED 2026-08-23: the pressure wrap does NOT reset the trio's
             * cnt -- it free-runs (24 bits) while the tree uses its low k0
             * bits, so the address sequence wraps and cnt == req mod 2^24,
             * exactly as on port 1.  ACC is judged on-model only. */
            d->walk_p0_cnt_ok = (rb0.cnt == (r0 & TGEN_WALK_STATUS_CNT_MASK));
            if (d->walk_p0_cnt_ok && r0 < HI_DEV_CNT_LIMIT && (r0 % 128) != 0)
                d->walk_p0_cnt_ok = (rb0.acc == plat_walk_acc(&d->w0, r0, 0));
            d->hw_acc0 = rb0.acc;
            d->hw_cnt0 = rb0.cnt;
        } else d->walk_p0_cnt_ok = 0;
        d->p0_ops_total = r0;
    }
    d->nsamp = p1_on
             ? (uint64_t)hi_dev_merge(wc, wp, nwin, HI_DEV_WIN_MIN_OPS,
                                      d->samp_ps, (long)d->nmax)
             : 0;
    if (nwin >= wmax) d->buf_full = 1;
    d->ndrop = ndrop;
    d->final_block = cur;
    if (win_open) {
        d->p0_ops_win = cum_p0 - p0_at_open;
        d->p0_win_s   = d->t1 - t_open;
        d->p0_busy_s  = t_p0_last > t_open ? t_p0_last - t_open : 0.0;
    }
    (void)tgen_walk_disarm(h);
out:
    free(wc); free(wp);
    d->done = rc == 0 ? 1 : 2;
    return NULL;
}

int hi_dev_start(hi_dev_t *d)
{
    if (!d || !d->opened) return -1;
    d->done = 0; d->pin_err = 0; d->stopping = 0;
    return pthread_create(&d->thr, NULL, hi_dev_fn, d) == 0 ? 0 : -1;
}

int hi_dev_wait(hi_dev_t *d)
{
    if (!d) return -1;
    pthread_join(d->thr, NULL);
    return d->done == 1 ? 0 : -1;
}

int hi_dev_flush(hi_dev_t *d)
{
    tgen_status_t st = TGEN_STATUS_INVALID;
    if (!d || !d->opened) return -1;
    /* Unconditional, and that is the v2 correction (ds §9 item 6).  The caller
     * used to decide by looking at the ROW's hint, which missed port 0: an
     * `alloc.dev(victim)` cell drives RdOwn and leaves the arena's lines E in
     * the device.  The next cell's holder then pays a link round trip on its
     * first write, inside the rung-0 baseline that every delta is measured
     * against.  Flushing when there was nothing to flush costs one command. */
    if (tgen_ext_flush_host(&d->h, &st) != 0 || st != TGEN_STATUS_SUCCESS) return -1;
    return 0;
}

void hi_dev_close(hi_dev_t *d)
{
    if (!d) return;
    if (d->opened) {
        (void)tgen_walk_disarm(&d->h);
        (void)tgen_pressure_disarm(&d->h);
        tgen_close(&d->h);
        d->opened = 0;
    }
    free(d->samp_ps);
    d->samp_ps = NULL;
}
