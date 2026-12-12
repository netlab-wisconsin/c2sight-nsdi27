/**
 * File: tests/unit/hi_interf_test.c
 * Author: Peichen Guo
 * Description:
 *   home_interference's s0 interferer pool (hi_interf.h).  No root, no FPGA,
 *   no NUMA node: everything runs on malloc'd memory with pin_freq=0, which
 *   is the pool's laptop mode (pin failures ignored, no P-state ramp).
 *
 *   Five things are pinned here, in this order of importance:
 *     1. NOTHING the pool does ever writes line offset 0.  Offset 0 holds the
 *        victim's chase pointer; a store there breaks the chain.  Both the
 *        slaved `ahead` sweeper and the paced `behind` worker are checked
 *        against a sentinel written at offset 0 of every line.
 *     2. The `behind` worker's stores land ONLY inside [cur-wb, cur-1] --
 *        block 3 and 4 for cur=5, wb=2 -- and nowhere else.  A store outside
 *        that window would touch a line the victim has not measured yet and
 *        silently destroy the dir=I cold-read property.
 *     3. The slaved sweeper neither overruns the victim (overruns == 0) nor
 *        leaves a block uncovered (covered_lines == every line of blocks
 *        1..NB-1, done_block == the last block).
 *     4. A sweeper parked while it WAITS for admission still parks, and stops
 *        without hanging the join -- the admission spin is the pool's one
 *        unbounded wait.  The same section pins the wa footprint cap.
 *     5. A READ group writes nothing at all (every byte of its own region
 *        survives, and the extent it must not look at survives too), and a
 *        PACED cell delivers its commanded rate -- the wave deadline, which
 *        every achieved-bandwidth number in this experiment rests on.
 */
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../src/experiments/home_interference/hi_interf.h"
#include "../../src/experiments/home_interference/hi_chain.h"

enum { NB = 16 };                        /* blocks in the fake co extent */
enum { UNREL_LINES = 4096 };             /* 256 KiB unrel region        */
#define SENTINEL_A 0xDEADBEEFCAFEull
#define SENTINEL_B 0x1111ull

int main(void)
{
    hi_flush_init();
    size_t bytes = (size_t)NB * HI_BLOCK_BYTES;
    char *ext = aligned_alloc(HI_LINE, bytes);
    assert(ext);

    /* The whole buffer is zeroed BEFORE the sentinels go in: the "was this
     * line stored to?" assertions below read offset HI_STORE_OFF, and on
     * fresh aligned_alloc pages that byte is only zero by luck.  Without this
     * memset a pool that wrote nothing at all could still pass them. */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL_A;   /* stands in for the chain ptr */

    _Atomic uint64_t cur = 0;
    int cpus[2] = {0, 1};

    /* --- ahead_wr: slaved block sweep, never overrunning the victim and
     *     never touching offset 0 ---------------------------------------- */
    hi_interf_cfg_t cfg = { .group = HI_G_AHEAD_WR, .nthreads = 2, .cpus = cpus,
        .extent_base = ext, .extent_blocks = NB, .wa_blocks = 4,
        .cur_block = &cur, .pin_freq = 0 };
    hi_interf_pool_t pool;
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -2);
    for (uint64_t b = 0; b < NB; b++) { atomic_store(&cur, b); usleep(3000); }

    /* Drain before the last publish.  atomic_store(&cur, NB) races the
     * sweeper's post-block `cur >= c` check, so asserting overruns == 0
     * without waiting would test this laptop's store bandwidth instead of the
     * admission logic.  done_block is the MIN over sweepers of the highest
     * block each finished, so done_block == NB-1 means every sweeper is done.
     * Bounded: a stuck sweeper must fail loudly, not hang. */
    hi_interf_counts_t c;
    int drained = 0;
    for (int i = 0; i < 3000; i++) {              /* <= ~3 s */
        hi_interf_snap(&pool, &c);
        if (c.done_block >= (uint64_t)(NB - 1)) { drained = 1; break; }
        usleep(1000);
    }
    if (!drained) {
        hi_interf_snap(&pool, &c);
        fprintf(stderr, "hi_interf_test: sweepers did not drain: done_block=%llu "
                "covered=%llu overruns=%llu\n",
                (unsigned long long)c.done_block,
                (unsigned long long)c.covered_lines,
                (unsigned long long)c.overruns);
        return 1;
    }
    atomic_store(&cur, NB);          /* the victim walked off the end */
    usleep(20000);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.overruns == 0);
    assert(c.done_block >= (uint64_t)(NB - 1));
    assert(c.covered_lines == (uint64_t)(NB - 1) * HI_LINES_PER_BLOCK); /* blocks 1..NB-1 */
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL_A);   /* chain ptr intact */
    for (size_t b = 1; b < NB; b++)                       /* blocks 1..15 written */
        assert(*(volatile uint8_t *)(ext + b * HI_BLOCK_BYTES + HI_STORE_OFF) != 0);

    /* --- behind_wr: stores only inside [cur-wb, cur-1] ------------------- */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL_B;
    atomic_store(&cur, 5);
    cfg.group = HI_G_BEHIND_FLUSH_WR; cfg.wb_blocks = 2;
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -1);            /* unpaced */
    usleep(50000);
    assert(hi_interf_park(&pool) == 0);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.iters > 0 && c.skipped == 0);
    for (size_t b = 0; b < NB; b++) {
        int touched = 0;
        for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            if (*(uint8_t *)(ext + b * HI_BLOCK_BYTES + l * HI_LINE + HI_STORE_OFF))
                { touched = 1; break; }
        assert(touched == (b == 3 || b == 4));   /* only the window's blocks */
    }
    /* The paced worker must respect offset 0 exactly like the sweeper does. */
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL_B);

    /* --- inwin_wr: stores only inside [cur, cur+w_in-1] ------------------
     * The mirror image of the behind case, and the assertion that separates
     * the two groups: at cur=5 behind wrote blocks 3-4, inwin must write
     * block 5 and nothing else.  If hi_is_write() had missed HI_G_INWIN_WR
     * the group would run the READ path and every block would come back
     * untouched -- that is the silent failure this pins. */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL_B;
    atomic_store(&cur, 5);
    cfg.group = HI_G_INWIN_FLUSH_WR; cfg.w_in_blocks = 1;
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -1);            /* unpaced */
    usleep(50000);
    assert(hi_interf_park(&pool) == 0);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.iters > 0 && c.skipped == 0);
    for (size_t b = 0; b < NB; b++) {
        int touched = 0;
        for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            if (*(uint8_t *)(ext + b * HI_BLOCK_BYTES + l * HI_LINE + HI_STORE_OFF))
                { touched = 1; break; }
        assert(touched == (b == 5));         /* the block the victim is in */
    }
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL_B);

    /* --- bhold_wr: behind window, NO flush; stores land ONLY behind ------ */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL_B;
    atomic_store(&cur, 5);
    cfg.group = HI_G_BEHIND_WR; cfg.wb_blocks = 2;
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -1);
    usleep(50000);
    assert(hi_interf_park(&pool) == 0);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.iters > 0 && c.skipped == 0);
    for (size_t b = 0; b < NB; b++) {
        int touched = 0;
        for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            if (*(uint8_t *)(ext + b * HI_BLOCK_BYTES + l * HI_LINE + HI_STORE_OFF))
                { touched = 1; break; }
        assert(touched == (b == 3 || b == 4));   /* [cur-wb, cur-1] only */
    }
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL_B);

    /* --- hold_wr: same window as inwin, NO flush; the store must land ----
     * (a hold group missed in hi_is_write() would run the read path and no
     * block would come back touched). Flush absence itself is not observable
     * from memory contents; what this pins is window membership + write. */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL_B;
    atomic_store(&cur, 5);
    cfg.group = HI_G_INWIN_WR; cfg.w_in_blocks = 1;
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -1);
    usleep(50000);
    assert(hi_interf_park(&pool) == 0);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.iters > 0 && c.skipped == 0);
    for (size_t b = 0; b < NB; b++) {
        int touched = 0;
        for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            if (*(uint8_t *)(ext + b * HI_BLOCK_BYTES + l * HI_LINE + HI_STORE_OFF))
                { touched = 1; break; }
        assert(touched == (b == 5));
    }
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL_B);

    /* --- inwin_wr at the end of the extent: clamp, do not run off ------- */
    memset(ext, 0, bytes);
    atomic_store(&cur, (uint64_t)(NB - 1));
    cfg.group = HI_G_INWIN_FLUSH_WR; cfg.w_in_blocks = 4;   /* reaches past the end */
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -1);
    usleep(30000);
    assert(hi_interf_park(&pool) == 0);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.iters > 0);
    for (size_t b = 0; b < NB - 1; b++)
        for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            assert(*(uint8_t *)(ext + b * HI_BLOCK_BYTES + l * HI_LINE
                                + HI_STORE_OFF) == 0);

    /* --- inwin with w_in == 0 is refused at config time ------------------
     * An empty in-window would make every draw a `skipped`, i.e. a `none`
     * cell wearing an `inwin` label.  hi_cfg_bad() must catch it. */
    cfg.group = HI_G_INWIN_RD; cfg.w_in_blocks = 0;
    assert(hi_interf_start(&pool, &cfg) != 0);
    cfg.group = HI_G_BEHIND_FLUSH_WR; cfg.wb_blocks = 2; cfg.w_in_blocks = 1;
    /* The two inwin cases above memset the arena, so re-lay the chain-pointer
     * sentinel the behind cases below still assert on. */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL_B;

    /* --- behind_wr with cur == 0: the window does not exist -------------
     * Without this the skipped counter is untested: at cur=5, wb=2 the picker
     * can never return -1, so the assertion above is nearly vacuous. */
    atomic_store(&cur, 0);
    assert(hi_interf_start(&pool, &cfg) == 0);    /* still behind_wr, wb=2 */
    hi_interf_release(&pool, -1);
    usleep(20000);
    assert(hi_interf_park(&pool) == 0);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.skipped > 0 && c.iters == 0);        /* all draw, none touched */
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL_B);

    /* --- ahead_wr parked while a sweeper WAITS for admission ------------
     * The admission spin is the pool's one unbounded wait (the victim stops
     * publishing at the end of a cell), and nothing above ever parks a
     * sweeper inside it.  If that spin did not exit on park, hi_interf_park
     * would time out and hi_interf_stop's join would hang forever, so the
     * park is timed rather than merely called: a broken spin fails here
     * instead of wedging `make check`.  With cur pinned at 0 and wa=4 the
     * sweeper also must stop dead after block 4, which pins the footprint
     * cap.  (This section is beyond the brief.) */
    atomic_store(&cur, 0);
    cfg.group = HI_G_AHEAD_WR;
    assert(hi_interf_start(&pool, &cfg) == 0);
    hi_interf_release(&pool, -2);
    int at_cap = 0;
    for (int i = 0; i < 3000; i++) {              /* <= ~3 s */
        hi_interf_snap(&pool, &c);
        if (c.done_block >= 4) { at_cap = 1; break; }
        usleep(1000);
    }
    assert(at_cap);
    struct timespec pt0, pt1;
    clock_gettime(CLOCK_MONOTONIC, &pt0);
    assert(hi_interf_park(&pool) == 0);           /* sweepers are mid-wait */
    clock_gettime(CLOCK_MONOTONIC, &pt1);
    double park_s = (double)(pt1.tv_sec - pt0.tv_sec)
                  + (double)(pt1.tv_nsec - pt0.tv_nsec) * 1e-9;
    assert(park_s < 2.0);                         /* park's own timeout is 5 s */
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);
    assert(c.done_block == 4);                    /* wa=4: never past cur+wa */
    assert(c.overruns == 0);

    /* --- unrel_rd, PACED: the only section that exercises a READ group, the
     *     unrel address window, and the wave deadline.  All three were dark:
     *     a read group that stored, a swapped unrel_base/extent_base, or a
     *     per-CHUNK instead of per-WAVE deadline would all have shipped green.
     *     (This section is beyond the brief.) */
    char *unrel = aligned_alloc(HI_LINE, (size_t)UNREL_LINES * HI_LINE);
    assert(unrel);
    memset(unrel, 0xA5, (size_t)UNREL_LINES * HI_LINE);  /* every byte survives */
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE) {
        *(uint64_t *)(ext + off)                  = SENTINEL_B;
        *(uint8_t  *)(ext + off + HI_STORE_OFF)   = 0x5A;
    }
    int cpus4[4] = {0, 1, 2, 3};
    const double target_gib_s = 0.25;             /* low: must not saturate */
    hi_interf_cfg_t ucfg = { .group = HI_G_UNREL_RD, .nthreads = 4,
        .cpus = cpus4, .unrel_base = unrel, .unrel_lines = UNREL_LINES,
        .extent_base = ext, .extent_blocks = NB, .wb_blocks = 2,
        .cur_block = &cur, .pin_freq = 0 };
    assert(hi_interf_start(&pool, &ucfg) == 0);
    struct timespec w0, w1;
    clock_gettime(CLOCK_MONOTONIC, &w0);
    hi_interf_release(&pool, target_gib_s);
    usleep(200000);
    assert(hi_interf_park(&pool) == 0);
    clock_gettime(CLOCK_MONOTONIC, &w1);
    hi_interf_snap(&pool, &c);
    hi_interf_stop(&pool);

    double win_s = (double)(w1.tv_sec - w0.tv_sec)
                 + (double)(w1.tv_nsec - w0.tv_nsec) * 1e-9;
    double want  = target_gib_s * (double)(1ull << 30) * win_s / (double)HI_LINE;
    double ratio = (double)c.iters / want;
    /* A per-CHUNK deadline instead of a per-WAVE one divides the delivered
     * rate by nthreads -- ratio 0.25 with these four threads.  The band has to
     * exclude that and nothing else: it stays loose on both sides so a loaded
     * box cannot flake it. */
    if (ratio < 0.4 || ratio > 2.0)
        fprintf(stderr, "hi_interf_test: paced rate off band: iters=%llu "
                "want=%.0f ratio=%.3f window=%.3f s\n",
                (unsigned long long)c.iters, want, ratio, win_s);
    assert(ratio > 0.4 && ratio < 2.0);
    assert(c.skipped == 0);
    for (size_t i = 0; i < (size_t)UNREL_LINES * HI_LINE; i++)
        assert(((const uint8_t *)unrel)[i] == 0xA5);   /* a READ writes NOTHING */
    for (size_t off = 0; off < bytes; off += HI_LINE) {  /* wrong window? */
        assert(*(uint64_t *)(ext + off)                == SENTINEL_B);
        assert(*(uint8_t  *)(ext + off + HI_STORE_OFF) == 0x5A);
    }

    /* --- unrel_rd, PACED, chunk_lines = 16: the wave is the pacing unit, so
     *     a 16x smaller chunk must deliver the SAME rate with 16x more waves.
     *     path1's L1 rung needs this (a 256-line wave invalidates a 512-line
     *     ring in one burst and the victim's p50 never sees it). */
    {
        hi_interf_cfg_t scfg = { .group = HI_G_UNREL_RD, .nthreads = 4,
            .cpus = cpus4, .unrel_base = unrel, .unrel_lines = UNREL_LINES,
            .extent_base = ext, .extent_blocks = NB, .wb_blocks = 2,
            .cur_block = &cur, .pin_freq = 0, .chunk_lines = 16 };
        assert(hi_interf_start(&pool, &scfg) == 0);
        struct timespec s0, s1;
        clock_gettime(CLOCK_MONOTONIC, &s0);
        hi_interf_release(&pool, target_gib_s);
        usleep(200000);
        assert(hi_interf_park(&pool) == 0);
        clock_gettime(CLOCK_MONOTONIC, &s1);
        hi_interf_snap(&pool, &c);
        hi_interf_stop(&pool);
        double sw = (double)(s1.tv_sec - s0.tv_sec)
                  + (double)(s1.tv_nsec - s0.tv_nsec) * 1e-9;
        double swant = target_gib_s * (double)(1ull << 30) * sw / (double)HI_LINE;
        double sratio = (double)c.iters / swant;
        if (sratio < 0.4 || sratio > 2.0)
            fprintf(stderr, "hi_interf_test: chunk16 paced rate off band: "
                    "iters=%llu want=%.0f ratio=%.3f\n",
                    (unsigned long long)c.iters, swant, sratio);
        assert(sratio > 0.4 && sratio < 2.0);
        assert(c.iters % 16 == 0);          /* chunks complete; none torn */
        assert(c.skipped == 0);
    }

    free(unrel);

    /* --- sweep_all: EVERY thread sweeps, and each line exactly once -------
     * Without the flag the pool caps at HI_MAX_SWEEPERS and the extra threads
     * idle -- correct for an interferer, wrong for path1 v3's HOLDER POOL,
     * where the thread count is the capacity knob (the per-holder pending
     * footprint is Wa x 2 MiB / nthreads and must fit one L2).  A silently
     * capped pool would put 6/4 of the intended footprint on each of four
     * cores instead of spreading it over six, and every gate would pass.
     *
     * The stripe is `line index % nsweep == tid` and each sweeper stores
     * tid+1, so the VALUE at each line names the thread that wrote it.  That
     * pins the stripe count (hence the sweeper count) AND exactly-once
     * coverage at the same time -- a doubled sweep would leave the same
     * values, but `iters` would then be twice the line count. */
    {
        enum { NSW = 6 };
        int cpus6[NSW] = {0, 1, 2, 3, 4, 5};
        memset(ext, 0, bytes);
        for (size_t off = 0; off < bytes; off += HI_LINE)
            *(uint64_t *)(ext + off) = SENTINEL_A;
        atomic_store(&cur, 0);

        hi_interf_cfg_t acfg = { .group = HI_G_AHEAD_WR, .nthreads = NSW,
            .cpus = cpus6, .extent_base = ext, .extent_blocks = NB,
            .wa_blocks = 4, .cur_block = &cur, .pin_freq = 0,
            .sweep_all = 1 };
        assert(hi_interf_start(&pool, &acfg) == 0);
        assert(pool.nsweep == NSW);         /* the cap is lifted            */
        hi_interf_release(&pool, -2);
        for (uint64_t b = 0; b < NB; b++) { atomic_store(&cur, b); usleep(3000); }
        int done = 0;
        for (int i = 0; i < 3000; i++) {
            hi_interf_snap(&pool, &c);
            /* The live accessor and the snapshot must agree: the probe reads
             * the former on every block boundary and the CSV reports the
             * latter, and a drift between them would show up as a G2 failure
             * on a healthy cell. */
            assert(hi_interf_done_block_now(&pool) >= c.done_block);
            if (c.done_block >= (uint64_t)(NB - 1)) { done = 1; break; }
            usleep(1000);
        }
        assert(done);
        atomic_store(&cur, NB);
        usleep(20000);
        hi_interf_snap(&pool, &c);
        hi_interf_stop(&pool);
        assert(c.overruns == 0);
        assert(c.covered_lines == (uint64_t)(NB - 1) * HI_LINES_PER_BLOCK);
        assert(c.iters        == (uint64_t)(NB - 1) * HI_LINES_PER_BLOCK);
        for (size_t b = 1; b < NB; b++)
            for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++) {
                const char *ln = ext + b * HI_BLOCK_BYTES + l * HI_LINE;
                assert(*(const uint8_t *)(ln + HI_STORE_OFF)
                       == (uint8_t)(l % NSW + 1));
                assert(*(const uint64_t *)ln == SENTINEL_A);  /* offset 0    */
            }
        /* Block 0 is never swept -- that is why the probe drops its samples. */
        for (size_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            assert(*(const uint8_t *)(ext + l * HI_LINE + HI_STORE_OFF) == 0);

        /* Same six threads WITHOUT the flag: back to the cap. */
        acfg.sweep_all = 0;
        atomic_store(&cur, 0);
        assert(hi_interf_start(&pool, &acfg) == 0);
        assert(pool.nsweep == HI_MAX_SWEEPERS);
        hi_interf_stop(&pool);
    }

    free(ext);
    printf("hi_interf_test: ALL PASS\n");
    return 0;
}
