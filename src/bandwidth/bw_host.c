/**
 * File: src/bandwidth/bw_host.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Implementation of include/bandwidth/bw_host.h — the host-side actors of
 *   the CXL.cache bandwidth harness (doc/bandwidth_test_plan.md).
 *
 *   Three things this file is responsible for, and why each is shaped the way
 *   it is:
 *
 *   1. Coherence setup states. A bandwidth number only means something once
 *      the starting cache state of the working set is known. "cold" purges the
 *      DCOH host cache (one D2H Flush-Host ext-op) and then CLFLUSHes every
 *      line, so every line starts Invalid everywhere. "dcoh_warm" pre-fills the
 *      device cache with an untimed device pass — the DCOH survives a TGEN soft
 *      reset (that resets the task FSM only), so the warm state carries into
 *      the measured run. "host_dirty/​host_shared" park the lines in a host
 *      core's cache so the measured actor has to snoop them out.
 *
 *   2. Multi-threaded host streaming workers. These are the DRAM / HDM controls
 *      and the "host reads a device-held line" case. Every worker pins itself
 *      with pthread_setaffinity_np and only THEN calls freqpin_cpu +
 *      freqpin_ramp_op_cpu: the PCU grants the top P-state only after seconds
 *      of sustained load on the core it is measuring, and an 800 MHz core turns
 *      a bandwidth number into a downclock measurement. Ramping before pinning
 *      ramps the wrong core.
 *
 *   3. Physical-core CPU selection. SMT siblings share one core's L1/L2 and
 *      one set of fill buffers, so putting two workers on a sibling pair buys
 *      almost no bandwidth while halving the per-worker number. Siblings are
 *      identified from sysfs, not from an assumed numbering rule.
 *
 *   Measurement discipline:
 *     * Only WHOLE 4 KiB blocks are counted. A worker that is stopped mid-block
 *       contributes nothing for that block, so bytes_done is never optimistic.
 *     * out->seconds is the MEASURED CLOCK_MONOTONIC interval, not the
 *       requested duration — thread start-up skew and the stop-to-join tail are
 *       inside the interval, so GiB/s is a lower bound rather than a guess.
 *     * The stop flag is polled once per 4 KiB block. Per-32 B polling would
 *       put a load of a contended line in the middle of the streaming loop and
 *       make the flag itself the bottleneck.
 *
 *   Why the target("avx2") pragma: the project CFLAGS carry no -mavx2 /
 *   -march=native (see the root Makefile), so the AVX2 intrinsics need a
 *   per-function target attribute to compile. Every function that touches
 *   __m256i lives inside the push_options block; nothing outside it passes a
 *   vector type across a call boundary.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* the Makefile already passes -D_GNU_SOURCE */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <sched.h>
#include <pthread.h>
#include <immintrin.h>

#include "bandwidth/bw_host.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_tgen.h"
#include "traffic_generator.h"
#include "freqpin.h"
#include "platform/plat_timer.h"

#define BW_LINE          64u              /* cache-line granularity           */
#define BW_BLK           4096u            /* accounting granularity           */
#define BW_VEC           32u              /* AVX2 vector width                */
#define BW_MAX_CPUS      1024
#define BW_DIRTY_WARN   (32ULL << 20)     /* ~LLC-way budget for one socket   */
/* Sapphire Rapids private L2 per core. This — not the LLC budget above — is
 * the boundary where a "dirty owner" corner stops being a CORE forward and
 * becomes a core-M/LLC-M mixture, which is exactly the confusion the A1/A4
 * split exists to resolve. */
#define BW_L2_BYTES      (2ULL << 20)
/* Per-socket L3 on this part, measured (bandwidth/window_bend + the 2026-08-07
 * host-LLC knee run: 60 MiB, not the 16 MiB an earlier pass reported). Past
 * this a CLDEMOTE-placed clean set can no longer be entirely LLC-resident, so
 * the host_llc premise degrades — which is exactly the knee that row measures,
 * hence a warning rather than a refusal. */
#define BW_LLC_BYTES     (60ULL << 20)

/* One virtually-contiguous piece of one chunk. Always a whole number of 4 KiB
 * blocks and at least 64 B aligned, so AVX2 aligned loads/stores are legal. */
typedef struct { char *p; size_t bytes; } bw_seg_t;

/* go / stop live on separate cache lines: they are polled by every worker, and
 * sharing a line would make the parent's "stop" store invalidate the line the
 * workers spin on for "go" (and vice versa) during thread start-up.
 *
 * @phase is the cold-pass conductor's baton and gets its own line for the same
 * reason: the parent stores it once per half-round while every worker spins on
 * it, so it must not share with the stop flag the same workers also poll. */
typedef struct {
    volatile int go;
    char         pad0[64 - sizeof(int)];
    volatile int stop;
    char         pad1[64 - sizeof(int)];
    volatile unsigned phase;   /* odd = FLUSH, even = READ; 0 = not started  */
    char         pad2[64 - sizeof(unsigned)];
} __attribute__((aligned(64))) bw_ctl_t;

/* The struct is cache-line aligned AND its size is rounded up to the alignment,
 * so worker i and worker i+1 never share a line. That matters for @done_phase,
 * which every worker stores twice per cold-pass round while the parent polls
 * all of them. */
typedef struct {
    const bw_seg_t *segs;      /* parent-owned; this worker's slice          */
    int             nsegs;
    int             cpu;
    int             is_write;
    int             use_nt;
    uint64_t        nt_fence_bytes;
    int             nt_payload_bytes;
    const bw_ctl_t *ctl;
    volatile int    ready;     /* worker -> parent: pinned and ramped        */
    /* Volatile and PUBLISHED EVERY PHASE, not only at exit: warm_pass runs
     * discarded warm-up rounds before the counted ones, and the only way to
     * leave those out of the total is to read the running count at the moment
     * the warm-up ends. The store sits just before the done_phase publish, so
     * a parent that has seen done_phase has seen the matching block count. */
    volatile uint64_t blocks;  /* worker -> parent: whole blocks completed   */
    volatile unsigned done_phase; /* worker -> parent: phase finished        */
    double          busy_s;    /* worker -> parent: its OWN read-phase time  */
} __attribute__((aligned(64))) bw_worker_t;

/* Read-kernel drain point. Volatile so the accumulated vector is a real
 * observable result and the load stream cannot be dead-code eliminated. */
static volatile uint64_t g_bw_sink;

/* freqpin_cpu() mutates a process-global table with no internal locking, so
 * concurrent workers must not enter it at the same time. */
static pthread_mutex_t g_freqpin_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_calib_once   = PTHREAD_ONCE_INIT;

/* freqpin_ramp_op_cpu() decides it is done by converting its measured floor to
 * nanoseconds; with an uncalibrated TSC that conversion returns 0, the ramp
 * exits on its first iteration and the core is left wherever the governor had
 * it. Calibrate once, from the parent, before any worker ramps. */
static void bw_calibrate_cb(void) { host_timer_calibrate(); }
static void bw_calibrate_once(void)
{
    if (host_timer_tsc_per_ns() <= 0.0) pthread_once(&g_calib_once, bw_calibrate_cb);
}

static int bw_pin_self(int cpu)
{
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(s), &s);
    if (rc != 0) {
        fprintf(stderr, "WARN pthread_setaffinity_np(cpu=%d): %s\n", cpu, strerror(rc));
        return -1;
    }
    return 0;
}

/* Pin the core clock, then ramp it. Order matters — see the file header. */
static void bw_pin_and_ramp(int cpu)
{
    (void)bw_pin_self(cpu);
    pthread_mutex_lock(&g_freqpin_lock);
    freqpin_cpu(cpu);
    pthread_mutex_unlock(&g_freqpin_lock);
    (void)freqpin_ramp_op_cpu();
}

static double bw_now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* Park the conducting thread on a core NO worker is using, and hand back the
 * affinity it had. This only matters in cold-pass mode, where the parent
 * spin-waits on the phase barrier INSIDE the timed section: left unpinned the
 * scheduler is free to put it on a worker's core, and that worker then runs
 * the measured pass at half speed.
 *
 * Placement is preference-ordered, and the order is not cosmetic. The parent
 * polls one cache line per worker; on the workers' own package those polls hit
 * locally, across UPI every one is a remote read and the barrier detection tail
 * grows. So: a free cpu on the workers' package first, any free cpu second, and
 * if the whole package is workers (the 32-thread column) say so — that cell's
 * conductor is sharing a core and its rate is a lower bound.
 *
 * @out_cpu receives the chosen cpu (or -1), so the row can record it.
 * Returns 0 if the affinity was changed and must be restored. */
static int bw_read_first_int(const char *path, int *out);

static int bw_cpu_package(int cpu)
{
    char path[192];
    int  pkg = -1;
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    return (bw_read_first_int(path, &pkg) == 0) ? pkg : -1;
}

static int bw_park_parent(const int *worker_cpus, int n, cpu_set_t *saved,
                          int *out_cpu, int want_cpu)
{
    if (out_cpu) *out_cpu = -1;
    if (sched_getaffinity(0, sizeof(*saved), saved) != 0) return -1;
    const int want_pkg = (n > 0) ? bw_cpu_package(worker_cpus[0]) : -1;

    /* An explicit conductor core beats the search below, because the search
     * assumes the rest of the package is idle and a cross-core corner is
     * precisely the case where it is not. Refuse a worker cpu: the caller
     * asked for a specific core, and quietly substituting another one would
     * hide the collision it was trying to avoid. */
    if (want_cpu > 0) {
        for (int i = 0; i < n; i++) {
            if (worker_cpus[i] == want_cpu) {
                fprintf(stderr, "bw_host_stream: conductor cpu %d is also a "
                        "worker; that worker's pass would read low\n", want_cpu);
                return -1;
            }
        }
        cpu_set_t s; CPU_ZERO(&s); CPU_SET(want_cpu, &s);
        if (sched_setaffinity(0, sizeof(s), &s) != 0) {
            fprintf(stderr, "bw_host_stream: cannot park the conductor on "
                    "cpu %d: %s\n", want_cpu, strerror(errno));
            return -1;
        }
        if (out_cpu) *out_cpu = want_cpu;
        if (want_pkg >= 0 && bw_cpu_package(want_cpu) != want_pkg)
            fprintf(stderr, "note bw_host_stream: conductor parked on cpu %d, "
                    "off the workers' package — each pass boundary costs one "
                    "interconnect crossing (~0.1 %% of a 300 us pass), and "
                    "neither actor's cores are disturbed\n", want_cpu);
        return 0;
    }

    for (int pass = 0; pass < 2; pass++) {          /* 0 = same package only */
        for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
            if (!CPU_ISSET(cpu, saved)) continue;
            int taken = 0;
            for (int i = 0; i < n; i++)
                if (worker_cpus[i] == cpu) { taken = 1; break; }
            if (taken) continue;
            if (pass == 0 && want_pkg >= 0 && bw_cpu_package(cpu) != want_pkg)
                continue;
            cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s);
            if (sched_setaffinity(0, sizeof(s), &s) == 0) {
                if (out_cpu) *out_cpu = cpu;
                if (pass == 1)
                    fprintf(stderr, "note bw_host_stream: conductor parked on "
                            "cpu %d, off the workers' package — barrier "
                            "detection crosses the interconnect\n", cpu);
                return 0;
            }
        }
    }
    fprintf(stderr, "WARN bw_host_stream: no spare core for the conductor; it "
            "will share a worker's core and that worker's pass reads low\n");
    return -1;
}

static void bw_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

/* ======================================================================== *
 *  (B) Host coherence setup: park every line in a named host cache state    *
 * ======================================================================== */

/* Round-robin sharding granularity (replan §6). The open-loop window is ~160
 * ops ≈ 10 KiB in flight, so 1 KiB blocks put ~10 distinct holder cores in
 * flight at once. Per-LINE striding would be worse, not better: a stride-k
 * walk uses 1/k of the L2 sets and conflict-evicts the very set it is meant
 * to hold. */
#define BW_SHARD_BLK      1024ULL
/* The span over which this part's L2 set index repeats: 2 MiB / 16 ways / 64 B
 * = 2048 sets, so bits [16:6] of the address, so 2048 x 64 B = 128 KiB.
 *
 * This constant is why BW_SPLIT_CONTIG exists. Under BW_SPLIT_RR1K core i owns
 * every k-th 1 KiB block, i.e. 16 consecutive sets out of every 16k, so it
 * touches only 2048/k distinct sets — and it puts window/k bytes in them. Lines
 * per set = (window/k / 64) / (2048/k) = window / 128Ki, independent of k: the
 * SAME per-set pressure one core walking the whole window creates. Round-robin
 * sharding therefore cannot raise aggregate residency by a single line.
 *
 * A contiguous slice of at least this span covers all 2048 sets uniformly, so
 * aligning each core's slice to it makes k x L2 real rather than nominal. */
#define BW_L2_SET_SPAN    (128ULL << 10)
/* Default self-eviction scratch: 4x this part's 2 MiB L2, so a single linear
 * pass is certain to have evicted every dirty working-set line into the LLC. */
#define BW_EVICT_DEFAULT  (8ULL << 20)
/* ALU iterations between two polls of the shared control line. ~4 k dependent
 * multiplies ≈ 1 µs at 4 GHz, so a holder reads one shared clean line about
 * once per microsecond — invisible next to a stream doing 10^8 ops/s. */
#define BW_KEEPALIVE_SPIN 4096

/* Bytes the setup should touch: the WINDOW, clamped to the buffer. Touching
 * the whole allocation instead would break the corners this exists for — a
 * 1 MiB working set is allocated at 2 MiB (below that the allocator falls
 * back to 4 KiB pages and the PA scatters), and 2 MiB is exactly the L2 size,
 * so a whole-allocation touch self-evicts the lines under test. */
static uint64_t bw_touch_limit(const bw_buf_t *buf, uint64_t window_bytes)
{
    if (window_bytes == 0 || window_bytes > (uint64_t)buf->bytes)
        return (uint64_t)buf->bytes;
    return window_bytes;
}

/* Shared stop / re-establish control. Its own cache line: every holder polls
 * it, and sharing a line with a per-worker field would turn each poll into a
 * coherence miss inside somebody else's measurement window. */
typedef struct {
    volatile int stop;
    volatile int epoch;        /* bumped to request a re-touch */
    char         pad[64 - 2 * sizeof(int)];
} __attribute__((aligned(64))) bw_hold_ctl_t;

typedef struct {
    const bw_buf_t *buf;
    uint64_t        limit;         /* window: bytes this corner covers      */
    uint64_t        place;         /* <= limit: bytes actually placed       */
    uint64_t        slice;         /* CONTIG: bytes per core                */
    int             cpu;
    int             idx;           /* worker index within the holder set    */
    int             k;             /* worker count                          */
    bw_split_t      split;
    bw_hold_mode_t  mode;
    uint64_t        evict_bytes;

    bw_hold_ctl_t  *ctl;
    volatile int    established;   /* worker -> parent                      */
    volatile int    done_epoch;    /* worker -> parent                      */
    volatile int    rc;
} __attribute__((aligned(64))) bw_hold_worker_t;

struct bw_holder {
    bw_hold_ctl_t     ctl;
    bw_hold_worker_t *w;
    pthread_t        *th;
    int               n;
    int               started;
};

/* Load->CLDEMOTE pipeline block. Small enough that every line of a block is
 * still in this core's L1 when the block's demote pass runs.
 *
 * THE REASON THIS IS BLOCKED AT ALL, measured 2026-08-08: a whole-window load
 * pass followed by a whole-window demote pass places NOTHING. This part's L3
 * is non-inclusive, so a CLEAN private-cache victim is simply DROPPED rather
 * than filled into L3 — an 8 MiB load pass therefore leaves only the last
 * ~2 MiB (the L2) anywhere at all, and CLDEMOTE on a line the core no longer
 * holds is a no-op. Witness on that first attempt: imc_cas_rd/op = 0.969, i.e.
 * every device read still went to DRAM. Demoting each block while it is still
 * resident is what turns the hint into a placement.
 *
 * The exact block size does NOT matter: 4 / 16 / 32 / 64 / 256 KiB all land
 * inside the run-to-run spread of the placement itself (measured 0.25-0.56
 * DRAM CAS/op at a fixed setting, n=3). 64 KiB is kept because it fits inside
 * the 2 MiB L2 with three orders of magnitude of margin and still bounds the
 * demote burst.
 *
 * KNOWN LIMIT OF THIS PLACEMENT, and why every host_llc row needs its witness:
 * a clean L3 line has no owner defending it, so ambient socket-1 L3 pressure
 * erodes the set while the stream runs. Residency measured between ~45 % and
 * ~95 % at identical settings depending on what else the machine was doing.
 * Keep the measured window short, read the per-point witness, and take the
 * --repeat-with-setup spot cells as the initial-state number. */
#define BW_LLC_BLK        (64ULL << 10)

uint64_t bw_hold_auto_cap(bw_hold_mode_t mode, int ncpus, bw_split_t split)
{
    if (ncpus < 1) ncpus = 1;
    switch (mode) {
    case BW_HOLD_DIRTY:
    case BW_HOLD_SHARED:
        /* The private L2 is per core, so k cores raise the ceiling — but only
         * when each one owns a contiguous slice. Under RR1K every core lands
         * in the same fraction of the sets it owns lines for, so the aggregate
         * is still one L2 (see BW_L2_SET_SPAN). Charging k x L2 there would
         * cap above the real capacity and quietly re-create the thrash the cap
         * exists to prevent. */
        return (split == BW_SPLIT_CONTIG)
                   ? (uint64_t)ncpus * BW_L2_BYTES : BW_L2_BYTES;
    case BW_HOLD_DIRTY_EVICT:
    case BW_HOLD_LLC:
        /* Both target the SHARED L3, so more cores place faster but not more.
         * BW_LLC_BYTES is the nominal 60 MiB; the clean placement's measured
         * residency edge is lower (24-32 MiB under ambient pressure), which is
         * a property of the erosion rather than of the capacity, so it is left
         * to the witness rather than baked in here. */
        return BW_LLC_BYTES;
    }
    return BW_CAP_OFF;
}

/* Bytes of a @limit-byte window that a (@mode, @ncpus, @split) holder places,
 * given the caller's @cap policy. Whole lines, never zero: a corner whose cap
 * rounds to nothing would report a rate with no source at all. */
static uint64_t bw_place_bytes(bw_hold_mode_t mode, int ncpus, bw_split_t split,
                               uint64_t limit, uint64_t cap)
{
    if (cap == 0) cap = bw_hold_auto_cap(mode, ncpus, split);
    uint64_t place = (cap < limit) ? cap : limit;
    place = (place / BW_LINE) * BW_LINE;
    if (place < BW_LINE) place = BW_LINE;
    if (place > limit)   place = limit;
    return place;
}

/* Does this worker own the line at global window offset @goff? */
static int bw_hold_owns(const bw_hold_worker_t *w, uint64_t goff)
{
    if (w->k <= 1) return 1;
    switch (w->split) {
    case BW_SPLIT_RR1K:
        return (int)((goff / BW_SHARD_BLK) % (uint64_t)w->k) == w->idx;
    case BW_SPLIT_CONTIG:
        /* slice * k >= place by construction (bw_holder_start rounds up), so
         * every placed offset falls inside some core's slice and no clamp is
         * needed — the last core simply owns a short one. */
        return goff / w->slice == (uint64_t)w->idx;
    case BW_SPLIT_NONE:
        break;
    }
    return 1;
}

/* CLFLUSH the window over global offsets [@from, @to). Used for the two
 * preconditions a placement needs: the region a core is about to own must
 * start from I, and the region the cap excluded must END in I. */
static void bw_hold_flush_range(const bw_buf_t *buf, uint64_t from, uint64_t to)
{
    uint64_t goff = 0;

    if (to <= from) return;
    _mm_mfence();
    for (int c = 0; c < buf->nchunks && goff < to; c++) {
        const char *base = (const char *)buf->chunks[c].virt;
        uint64_t nb = (uint64_t)buf->chunks[c].bytes;
        for (uint64_t off = 0; off < nb; off += BW_LINE) {
            uint64_t g = goff + off;
            if (g >= to)   break;
            if (g >= from) _mm_clflush(base + off);
        }
        goff += nb;
    }
    _mm_mfence();
}

/* Establish the CLEAN-LLC source: load a block into this core's L1/L2, then
 * immediately CLDEMOTE that block out to the shared L3. The core ends up
 * holding nothing, so the device's request is served by the CHA from L3 with
 * no snoop and no DRAM CAS.
 *
 * cldemote is written as inline asm rather than _cldemote() because the
 * project CFLAGS carry no -mcldemote / -march=native; the mnemonic is accepted
 * by binutils >= 2.34, and CLDEMOTE is a documented NOP on parts without
 * CPUID.07H.ECX[25], so this cannot fault. It is architecturally a HINT even
 * where implemented — which is why a host_llc row is only ever published
 * beside its src_clean witness (llc_s/llc_e ~ 1, sf ~ 0). */
static void bw_hold_place_llc(bw_hold_worker_t *w)
{
    const bw_buf_t *buf = w->buf;
    uint64_t goff = 0;
    uint64_t acc  = 0;

    for (int c = 0; c < buf->nchunks && goff < w->place; c++) {
        const char *base = (const char *)buf->chunks[c].virt;
        size_t nb = buf->chunks[c].bytes;
        if (goff + nb > w->place) nb = (size_t)(w->place - goff);

        for (size_t blk = 0; blk < nb; blk += BW_LLC_BLK) {
            size_t end = blk + BW_LLC_BLK;
            if (end > nb) end = nb;
            for (size_t off = blk; off < end; off += BW_LINE) {
                if (!bw_hold_owns(w, goff + off)) continue;
                acc += *(const volatile uint64_t *)(base + off);
            }
            /* The loads must have completed before the demotes: CLDEMOTE only
             * moves a line the core actually holds. */
            _mm_mfence();
            for (size_t off = blk; off < end; off += BW_LINE) {
                if (!bw_hold_owns(w, goff + off)) continue;
                __asm__ __volatile__("cldemote (%0)" :: "r"(base + off) : "memory");
            }
        }
        goff += buf->chunks[c].bytes;
    }
    __asm__ __volatile__("" :: "r"(acc));
    _mm_mfence();
}

/* Touch this worker's share of the first @limit bytes.
 *
 * Ownership is decided from the GLOBAL byte offset, not from a per-chunk one,
 * so a fragmented buffer shards exactly the same way a contiguous one does.
 * One 8 B access per 64 B line: a store takes the line to M through an RFO, a
 * load leaves it E (S once a second agent reads it). Deliberately no CLFLUSH —
 * the whole point is that the line is still RESIDENT when the measured actor
 * comes for it. */
static void bw_hold_touch(bw_hold_worker_t *w)
{
    const bw_buf_t *buf = w->buf;
    const int is_dirty  = (w->mode == BW_HOLD_DIRTY ||
                           w->mode == BW_HOLD_DIRTY_EVICT);
    uint64_t goff = 0;

    /* A clean-holder corner must start from I, or it does not establish E.
     *
     * A load only grants E when this core ends up the SOLE copy. On the very
     * first establish the buffer was just faulted in, so the zeroing store left
     * it in some other core's cache; on a --repeat-with-setup re-establish the
     * device has already read it, so THIS core's own copy is S and a load is a
     * plain S hit that changes nothing. Either way a bare load yields S, and
     * the corner silently reports a shared-source number under a clean-E name.
     * CLFLUSH is coherence-domain-wide, so flushing first also back-invalidates
     * the DCOH's copy and the reload comes back as the sole clean host copy.
     *
     * BW_HOLD_LLC needs exactly the same precondition for a different reason:
     * CLDEMOTE moves a line the core HAS. Demoting a line that was already S in
     * the LLC (or still device-held) leaves the previous placement in place, so
     * the "clean LLC, no core copy" premise would be inherited rather than
     * established.
     *
     * ONLY for a single-core holder. With k cores (host_shared_multi) the whole
     * point is k sharers, and there is no barrier between holder threads — core
     * j's flush would invalidate core i's freshly loaded copy and the k-sharer
     * premise would collapse into a race. */
    if ((w->mode == BW_HOLD_SHARED || w->mode == BW_HOLD_LLC) &&
        (w->k == 1 || w->split != BW_SPLIT_NONE)) {
        /* EACH WORKER FLUSHES ONLY WHAT IT IS ABOUT TO OWN. There is no
         * barrier between holder threads, so a worker that flushed the whole
         * placed range would invalidate the slices its peers had already
         * loaded, and a k-core clean split would end as "whatever survived the
         * last thread to start" -- exactly the sole-clean-copy premise it
         * exists to establish. Under BW_SPLIT_CONTIG the owned region is one
         * contiguous slice, so it is one range call; every other split falls
         * back to the whole range, which is correct because k == 1 there (the
         * only k > 1 non-contiguous case is host_shared_multi, and that one is
         * excluded above). */
        if (w->k > 1 && w->split == BW_SPLIT_CONTIG) {
            uint64_t from = (uint64_t)w->idx * w->slice;
            uint64_t to   = from + w->slice;
            if (to > w->place) to = w->place;
            bw_hold_flush_range(buf, from, to);
        } else {
            bw_hold_flush_range(buf, 0, w->place);
        }
    }

    /* The capped-off tail must end Invalid, not merely untouched: under
     * --repeat-with-setup an allocating hint leaves the previous pass's copy
     * in the DCOH, so an untouched tail would be served as a stale device-cache
     * hit. Worker 0 alone, because the tail is outside every worker's slice and
     * k redundant flush passes would only lengthen the placement window. */
    if (w->idx == 0)
        bw_hold_flush_range(buf, w->place, w->limit);

    if (w->mode == BW_HOLD_LLC) { bw_hold_place_llc(w); return; }

    /* Accumulate the read stream in a LOCAL, then consume it once with an empty
     * asm. Sinking each load into the shared g_bw_sink instead would store to
     * one global line per 64 B touched, so k holder cores would ping-pong that
     * single line k x lines times purely as an artefact of the harness - for a
     * 1 MiB set over 8 cores that is 131 072 needless cross-core invalidations
     * inside the state we are trying to establish cleanly. */
    uint64_t acc = 0;

    for (int c = 0; c < buf->nchunks && goff < w->place; c++) {
        char  *base = (char *)buf->chunks[c].virt;
        size_t nb   = buf->chunks[c].bytes;
        if (goff + nb > w->place) nb = (size_t)(w->place - goff);

        for (size_t off = 0; off < nb; off += BW_LINE) {
            if (!bw_hold_owns(w, goff + off)) continue;
            volatile uint64_t *p = (volatile uint64_t *)(base + off);
            if (is_dirty) *p = 0xD1B7D1B7D1B7D1B7ULL;
            else          acc += *p;
        }
        goff += buf->chunks[c].bytes;
    }
    __asm__ __volatile__("" :: "r"(acc));
    _mm_mfence();

    if (w->mode != BW_HOLD_DIRTY_EVICT) return;

    /* Self-evict: read a private scratch buffer several times the L2 so every
     * dirty working-set line is written back into the LLC. Allocated and first
     * touched HERE, after pinning, so it faults onto this core's own node and
     * cannot pull remote traffic into the window. */
    size_t sz = (size_t)(w->evict_bytes ? w->evict_bytes : BW_EVICT_DEFAULT);
    char *scratch = aligned_alloc(64, sz);
    if (!scratch) {
        fprintf(stderr, "WARN holder cpu %d: cannot allocate %zu B evict "
                "scratch; the set stays a core-M/LLC-M mixture\n", w->cpu, sz);
        w->rc = -1;
        return;
    }
    memset(scratch, 0xA5, sz);
    /* Two passes: the first competes with the dirty victims still draining out
     * of the L2, the second walks a settled cache. */
    for (int pass = 0; pass < 2; pass++) {
        uint64_t sacc = 0;
        for (size_t off = 0; off < sz; off += BW_LINE)
            sacc += *(volatile uint64_t *)(scratch + off);
        __asm__ __volatile__("" :: "r"(sacc));
    }
    _mm_mfence();
    free(scratch);
}

static void *bw_hold_fn(void *argp)
{
    bw_hold_worker_t *w = argp;
    bw_pin_and_ramp(w->cpu);

    bw_hold_touch(w);
    w->done_epoch  = w->ctl->epoch;
    w->established = 1;

    /* Keep-alive. A dependent 64-bit multiply chain lives entirely in
     * registers, so it holds the P-state without issuing a single memory
     * reference — the holder adds nothing to the coherence window it is
     * standing in. The result is consumed by an empty asm so the optimiser
     * cannot delete the chain, and never stored, so no line is dirtied. */
    uint64_t x = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(unsigned)w->cpu;
    while (!w->ctl->stop) {
        for (int i = 0; i < BW_KEEPALIVE_SPIN; i++)
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        __asm__ __volatile__("" :: "r"(x));

        int ep = w->ctl->epoch;
        if (ep != w->done_epoch) {          /* --repeat-with-setup asked for a redo */
            bw_hold_touch(w);
            w->done_epoch = ep;
        }
    }
    return NULL;
}

/* Block until every worker has published @want as its epoch. */
static void bw_hold_wait(bw_holder_t *h, int want)
{
    for (int i = 0; i < h->started; i++) {
        while (!h->w[i].established || h->w[i].done_epoch != want)
            _mm_pause();
    }
}

bw_holder_t *bw_holder_start(const bw_buf_t *buf, const bw_hold_cfg_t *cfg)
{
    if (!buf || buf->nchunks <= 0 || !cfg ||
        cfg->ncpus < 1 || cfg->ncpus > BW_HOLD_MAX_CPUS) {
        fprintf(stderr, "bw_holder_start: bad arguments\n");
        return NULL;
    }
    uint64_t limit = bw_touch_limit(buf, cfg->window_bytes);

    uint64_t place = bw_place_bytes(cfg->mode, cfg->ncpus, cfg->split,
                                    limit, cfg->cap_bytes);

    if (place < limit)
        fprintf(stderr,
                "INFO capacity cap: placing %.2f MiB of the %.2f MiB window "
                "(%.1f %%) in the named structure; the remaining %.2f MiB is "
                "CLFLUSHed to I. This corner is a KNOWN MIXTURE — expect the "
                "device witness near %.2f DRAM CAS/op.\n",
                (double)place / (1024.0 * 1024.0),
                (double)limit / (1024.0 * 1024.0),
                100.0 * (double)place / (double)limit,
                (double)(limit - place) / (1024.0 * 1024.0),
                1.0 - (double)place / (double)limit);
    else if (cfg->mode == BW_HOLD_DIRTY && limit > BW_DIRTY_WARN)
        /* Only reachable with the cap explicitly off. Beyond LLC capacity the
         * earliest dirty lines are written back and downgraded before the last
         * ones are touched, so "a host core owns the whole set in M" stops
         * being true, and nothing in the output says which lines survived. */
        fprintf(stderr,
                "WARN uncapped host_dirty set is %.1f MiB (> %.0f MiB): lines "
                "beyond LLC capacity self-writeback, so the dirty-owner premise "
                "degrades and the surviving fraction is unknown\n",
                (double)limit / (1024.0 * 1024.0),
                (double)BW_DIRTY_WARN / (1024.0 * 1024.0));

    /* Contiguous slices are aligned to the L2 set-repeat span where the window
     * allows it, so every core's slice covers all 2048 sets uniformly and k
     * cores really hold k x L2 rather than k x (a fraction of L2).
     *
     * Rounded UP, never down. Down-rounding leaves place - k*slice bytes over
     * and the only place to put them is the last core, which then holds
     * place/k + (k-1)*gran — for an odd k that exceeds the very per-core L2 the
     * cap was computed from, silently re-creating the self-eviction the cap
     * exists to prevent. Rounding up instead guarantees slice*k >= place, so
     * the last core holds LESS (possibly nothing) and no core ever exceeds
     * ceil(place/k) rounded to a granule that divides the L2. */
    uint64_t slice = (place + (uint64_t)cfg->ncpus - 1) / (uint64_t)cfg->ncpus;
    uint64_t gran  = (slice >= BW_L2_SET_SPAN) ? BW_L2_SET_SPAN : BW_LINE;
    slice = ((slice + gran - 1) / gran) * gran;
    if (slice < BW_LINE) slice = BW_LINE;

    /* Rounding up can leave the tail cores with nothing when the placed prefix
     * is not a clean multiple of k granules. They still pin and ramp, so the
     * corner looks like a k-core source while fewer cores actually hold it —
     * exactly the mislabelling the split exists to avoid. */
    if (cfg->split == BW_SPLIT_CONTIG && cfg->ncpus > 1) {
        uint64_t owning = (place + slice - 1) / slice;
        if (owning < (uint64_t)cfg->ncpus)
            fprintf(stderr,
                    "WARN contiguous split: %.2f MiB over %d cores rounds to a "
                    "%.2f MiB slice, so only %" PRIu64 " core(s) hold any lines. "
                    "Pick a window that is a multiple of %d x %.0f KiB, or a k "
                    "that divides it.\n",
                    (double)place / (1024.0 * 1024.0), cfg->ncpus,
                    (double)slice / (1024.0 * 1024.0), owning,
                    cfg->ncpus, (double)gran / 1024.0);
    }

    bw_calibrate_once();

    bw_holder_t *h = calloc(1, sizeof(*h));
    if (!h) { fprintf(stderr, "bw_holder_start: out of memory\n"); return NULL; }
    h->n  = cfg->ncpus;
    h->w  = aligned_alloc(64, (size_t)h->n * sizeof(*h->w));
    h->th = calloc((size_t)h->n, sizeof(*h->th));
    if (!h->w || !h->th) {
        fprintf(stderr, "bw_holder_start: out of memory\n");
        free(h->w); free(h->th); free(h);
        return NULL;
    }
    memset(h->w, 0, (size_t)h->n * sizeof(*h->w));
    memset(&h->ctl, 0, sizeof(h->ctl));

    for (int i = 0; i < h->n; i++) {
        h->w[i].buf         = buf;
        h->w[i].limit       = limit;
        h->w[i].place       = place;
        h->w[i].slice       = slice;
        h->w[i].cpu         = cfg->cpus[i];
        h->w[i].idx         = i;
        h->w[i].k           = h->n;
        h->w[i].split       = cfg->split;
        h->w[i].mode        = cfg->mode;
        h->w[i].evict_bytes = cfg->evict_bytes;
        h->w[i].ctl         = &h->ctl;
        h->w[i].done_epoch  = -1;
        int e = pthread_create(&h->th[i], NULL, bw_hold_fn, &h->w[i]);
        if (e != 0) {
            fprintf(stderr, "bw_holder_start: pthread_create %d: %s\n",
                    i, strerror(e));
            break;
        }
        h->started++;
    }
    if (h->started != h->n) { bw_holder_stop(h); return NULL; }

    bw_hold_wait(h, 0);
    /* Honour the same contract bw_holder_reestablish does. A worker only sets
     * rc on a real failure to build its state — today that is a failed
     * self-eviction scratch allocation — and reporting success there would
     * hand back an A4 "LLC-M, no core copy" corner that is actually the
     * core-M/LLC-M mixture A4 exists to separate. Losing the cell is the
     * correct trade against publishing a mislabelled number. */
    for (int i = 0; i < h->started; i++) {
        if (h->w[i].rc != 0) {
            fprintf(stderr, "bw_holder_start: holder cpu %d failed to establish "
                    "its state (rc=%d); refusing the corner\n",
                    h->w[i].cpu, h->w[i].rc);
            bw_holder_stop(h);
            return NULL;
        }
    }
    return h;
}

int bw_holder_reestablish(bw_holder_t *h)
{
    if (!h || h->started < 1) return 0;
    int want = h->ctl.epoch + 1;
    h->ctl.epoch = want;
    bw_hold_wait(h, want);
    for (int i = 0; i < h->started; i++)
        if (h->w[i].rc != 0) return -1;
    return 0;
}

uint64_t bw_holder_placed_bytes(const bw_holder_t *h)
{
    return (h && h->started > 0) ? h->w[0].place : 0;
}

void bw_holder_stop(bw_holder_t *h)
{
    if (!h) return;
    h->ctl.stop = 1;
    for (int i = 0; i < h->started; i++) pthread_join(h->th[i], NULL);
    free(h->w); free(h->th); free(h);
}

/* ======================================================================== *
 *  (A) Setup-state dispatch                                                 *
 * ======================================================================== */

/* "<name>:<cpu>" -> cpu. Rejects a missing / empty / non-numeric suffix rather
 * than silently defaulting to CPU 0, which would put the holder on the wrong
 * socket and quietly change what the run measures. */
static int bw_parse_cpu_suffix(const char *s, int *cpu)
{
    const char *c = strchr(s, ':');
    if (!c || c[1] == '\0') return -1;
    char *end = NULL;
    long v = strtol(c + 1, &end, 10);
    if (end == c + 1 || *end != '\0' || v < 0 || v >= BW_MAX_CPUS) return -1;
    *cpu = (int)v;
    return 0;
}

/* Parse "c0,c1,c2" into @out. Returns the count, or -1 on any malformed or
 * out-of-range entry — a silently-truncated CPU list would quietly change k,
 * which is the independent variable of the whole A2 lever. */
static int bw_parse_cpus(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    if (!p || !*p) return -1;
    while (*p) {
        if (n >= max) return -1;
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p || v < 0 || v >= BW_MAX_CPUS) return -1;
        out[n++] = (int)v;
        p = end;
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return n;
}

/* Fill @cfg from a setup string, or return -1 if it is not a holder setup.
 * Shared by bw_setup_state and bw_setup_valid so the CLI validator and the
 * executor can never disagree about what is legal. */
static int bw_hold_cfg_parse(const char *setup, bw_hold_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    /* The three "<name>:k:c0,c1,..." forms. k is redundant with the list length
     * on purpose: it is the declared independent variable, so a mismatch is a
     * typo in the sweep and must fail loudly, not silently run k-1. */
    static const struct {
        const char    *pfx;
        size_t         len;
        bw_hold_mode_t mode;
        bw_split_t     split;
    } kforms[] = {
        { "host_dirty_shard:", 17, BW_HOLD_DIRTY, BW_SPLIT_RR1K   },
        { "host_dirty_split:", 17, BW_HOLD_DIRTY, BW_SPLIT_CONTIG },
        { "host_clean_split:", 17, BW_HOLD_SHARED, BW_SPLIT_CONTIG },
        { "host_llc_split:",   15, BW_HOLD_LLC,   BW_SPLIT_CONTIG },
    };
    for (size_t i = 0; i < sizeof(kforms) / sizeof(kforms[0]); i++) {
        if (strncmp(setup, kforms[i].pfx, kforms[i].len)) continue;
        const char *p = setup + kforms[i].len;
        char *end = NULL;
        long k = strtol(p, &end, 10);
        if (end == p || *end != ':' || k < 1 || k > BW_HOLD_MAX_CPUS) return -1;
        cfg->ncpus = bw_parse_cpus(end + 1, cfg->cpus, BW_HOLD_MAX_CPUS);
        if (cfg->ncpus != (int)k) return -1;
        cfg->mode  = kforms[i].mode;
        cfg->split = kforms[i].split;
        return 0;
    }
    if (!strncmp(setup, "host_shared_multi:", 18)) {
        cfg->ncpus = bw_parse_cpus(setup + 18, cfg->cpus, BW_HOLD_MAX_CPUS);
        if (cfg->ncpus < 1) return -1;
        cfg->mode  = BW_HOLD_SHARED;
        cfg->split = BW_SPLIT_NONE;   /* every core touches every line        */
        return 0;
    }
    if (!strncmp(setup, "host_dirty_evict:", 17)) {
        if (bw_parse_cpu_suffix(setup, &cfg->cpus[0]) != 0) return -1;
        cfg->ncpus = 1;
        cfg->mode  = BW_HOLD_DIRTY_EVICT;
        return 0;
    }
    if (!strncmp(setup, "host_dirty:", 11)) {
        if (bw_parse_cpu_suffix(setup, &cfg->cpus[0]) != 0) return -1;
        cfg->ncpus = 1;
        cfg->mode  = BW_HOLD_DIRTY;
        return 0;
    }
    if (!strncmp(setup, "host_shared:", 12)) {
        if (bw_parse_cpu_suffix(setup, &cfg->cpus[0]) != 0) return -1;
        cfg->ncpus = 1;
        cfg->mode  = BW_HOLD_SHARED;
        return 0;
    }
    if (!strncmp(setup, "host_llc:", 9)) {
        if (bw_parse_cpu_suffix(setup, &cfg->cpus[0]) != 0) return -1;
        cfg->ncpus = 1;
        cfg->mode  = BW_HOLD_LLC;
        return 0;
    }
    return -1;
}

/* "dcoh_warm" or "dcoh_warm:<nc|shared|owned>".
 *
 * The optional suffix decouples the WARM hint from the MEASURED hint. Without
 * it, warming an `nc` measurement is a no-op (RdCurr never allocates in the
 * DCOH) and the row silently becomes the cold-DRAM row under an HMC-hit name.
 * Returns 0 and writes the read-space hint4 into *@out_hint4 when a suffix is
 * present, 0 with *@out_have = 0 for the bare form, -1 if this is not a
 * dcoh_warm setup at all, and -2 for a dcoh_warm with an unknown hint (which
 * must fail loudly rather than fall back to the measured hint). */
static int bw_warm_hint_parse(const char *setup, uint8_t *out_hint4, int *out_have)
{
    *out_have = 0;
    *out_hint4 = 0;
    if (strncmp(setup, "dcoh_warm", 9) != 0) return -1;
    if (setup[9] == '\0') return 0;
    if (setup[9] != ':') return -1;

    const char *n = setup + 10;
    if      (!strcmp(n, "nc"))     *out_hint4 = TGEN_HINT_RD_NC;
    else if (!strcmp(n, "shared")) *out_hint4 = TGEN_HINT_RD_SHARED;
    else if (!strcmp(n, "owned"))  *out_hint4 = TGEN_HINT_RD_OWNED;
    else return -2;
    *out_have = 1;
    return 0;
}

int bw_setup_placed_preview(const char *setup, uint64_t window_bytes,
                            uint64_t cap_bytes, uint64_t *out_placed,
                            int *out_ncpus)
{
    bw_hold_cfg_t cfg;
    if (!setup || !window_bytes || bw_hold_cfg_parse(setup, &cfg) != 0)
        return -1;
    if (out_placed)
        *out_placed = bw_place_bytes(cfg.mode, cfg.ncpus, cfg.split,
                                     window_bytes, cap_bytes);
    if (out_ncpus) *out_ncpus = cfg.ncpus;
    return 0;
}

int bw_setup_valid(const char *setup)
{
    if (!setup) return -1;
    if (!strcmp(setup, "none") || !strcmp(setup, "cold") ||
        !strcmp(setup, "cold_hdm")) return 0;
    uint8_t wh; int have;
    int w = bw_warm_hint_parse(setup, &wh, &have);
    if (w == 0)  return 0;
    if (w == -2) return -1;      /* dcoh_warm:<garbage> — reject, never default */
    bw_hold_cfg_t cfg;
    return bw_hold_cfg_parse(setup, &cfg) == 0 ? 0 : -1;
}

int bw_setup_state(tgen_handle_t *h, const bw_buf_t *buf, const char *setup,
                   uint8_t measure_hint4, uint64_t window_bytes,
                   uint64_t cap_bytes, bw_holder_t **out_holder)
{
    if (out_holder) *out_holder = NULL;
    if (!buf || buf->nchunks <= 0 || !setup) {
        fprintf(stderr, "bw_setup_state: bad arguments\n");
        return -1;
    }

    /* "none" exists so a host actor can run without ever opening the BAR —
     * the precondition for co-running it against a separate device-actor
     * process, since two processes cannot drive the one TGEN task FSM. */
    if (strcmp(setup, "none") == 0) return 0;

    if (strcmp(setup, "cold") == 0 || strcmp(setup, "cold_hdm") == 0) {
        const int want_dev = (strcmp(setup, "cold_hdm") == 0);
        /* Device side first: Flush-Host drops every DCOH-held host-memory line.
         * A host-only control run may legitimately pass h == NULL.
         *
         * Flush-Dev is the DEVICE-memory (HDM) cache, and it is only issued for
         * `cold_hdm`. Splitting the two is deliberate: a host-DRAM corner has
         * no HDM lines to purge, and issuing an extra ext-op on every cell
         * would add device state changes to corners that are supposed to be
         * about the host. The HDM source row needs it, because that row's
         * whole question is media-vs-HDM$ and a warm HDM$ answers it wrongly. */
        if (h) {
            tgen_status_t st = TGEN_STATUS_INVALID;
            if (tgen_ext_flush_host(h, &st) != 0) {
                fprintf(stderr, "bw_setup_state(%s): DCOH host-cache flush failed "
                        "(status %s)\n", setup, tgen_status_str(st));
                return -1;
            }
            if (want_dev) {
                st = TGEN_STATUS_INVALID;
                if (tgen_ext_flush_dev(h, &st) != 0) {
                    fprintf(stderr, "bw_setup_state(cold_hdm): DCOH device-cache "
                            "flush failed (status %s)\n", tgen_status_str(st));
                    return -1;
                }
            }
        } else if (want_dev) {
            fprintf(stderr, "bw_setup_state(cold_hdm): needs an open TGEN handle "
                    "(the HDM cache can only be flushed from the device side)\n");
            return -1;
        }
        /* Then the host side. CLFLUSH is coherence-domain-wide, so one pass
         * from this CPU invalidates the line in every host cache on both
         * sockets; no per-socket repetition is needed. */
        _mm_mfence();
        for (int c = 0; c < buf->nchunks; c++) {
            const char *p = (const char *)buf->chunks[c].virt;
            for (size_t off = 0; off < buf->chunks[c].bytes; off += BW_LINE)
                _mm_clflush(p + off);
        }
        _mm_mfence();
        return 0;
    }

    uint8_t warm_hint4 = 0;
    int     have_warm_hint = 0;
    int     warm_rc = bw_warm_hint_parse(setup, &warm_hint4, &have_warm_hint);
    if (warm_rc == -2) {
        fprintf(stderr, "bw_setup_state: bad warm hint in '%s' "
                "(dcoh_warm[:nc|shared|owned])\n", setup);
        return -1;
    }
    if (warm_rc == 0) {
        if (!h) {
            fprintf(stderr, "bw_setup_state(%s): needs an open TGEN handle\n", setup);
            return -1;
        }
        /* One untimed read pass, so the DCOH ends up holding the working set
         * before the measured run starts.
         *
         * Bare `dcoh_warm` uses the MEASURED hint verbatim in the READ encoding
         * space. For a write measurement the caller's hint number therefore
         * lands on a different hint here (WR_NC 0x0 -> RD_NC, WR_OWNED 0x1 ->
         * RD_SHARED, WR_NC_PUSH 0x2 -> RD_OWNED); that is the contract in
         * bw_host.h. `dcoh_warm:<hint>` overrides it explicitly — the only way
         * to warm the DCOH for an `nc` measurement, since RdCurr allocates
         * nothing. */
        bw_dev_cfg_t dc = {
            .hint4     = have_warm_hint ? warm_hint4 : measure_hint4,
            .is_write  = 0,
            .loops     = 1,
            .chain     = BW_CHAIN_QUEUED,
            .mode      = 0,
            /* Split long chunks: the warm pass is untimed, so the only thing
             * that matters is that no single TGEN task runs long enough to trip
             * the driver's completion timeout on a large buffer. */
            .max_times = 65536u,
            /* ONE PORT, PINNED, and deliberately not inherited from whatever
             * the measured stream will use. This is a setup pass: its only job
             * is to leave lines in the DCOH, and it succeeds identically at
             * 398 and at 800 Mops/s. Pinning it keeps the warm state
             * independent of the port count under test, so a 1-vs-2 pair
             * differs in the measured stream and nothing else — and it stops a
             * future default change from silently altering what "warm" means
             * on every dcoh_warm row ever recorded. */
            .ports     = 1,
            /* Warm exactly what will be measured — see bw_host.h. */
            .window_bytes = window_bytes,
        };
        bw_dev_res_t dr;
        memset(&dr, 0, sizeof(dr));
        if (bw_dev_stream(h, buf, &dc, &dr) != 0) {
            fprintf(stderr, "bw_setup_state(dcoh_warm): device warm pass failed "
                    "(err %d, %llu/%llu ops)\n", dr.err,
                    (unsigned long long)dr.completed_ops,
                    (unsigned long long)dr.issued_ops);
            return -1;
        }
        return 0;
    }

    /* Every remaining legal setup parks lines in host caches and therefore
     * needs live holder cores. Handing the holder back (rather than joining
     * it here) is the whole G1 fix: the cores must still be ramped, and must
     * still be able to answer a snoop at full speed, while the device streams. */
    bw_hold_cfg_t hc;
    if (bw_hold_cfg_parse(setup, &hc) != 0) {
        fprintf(stderr, "bw_setup_state: unknown setup '%s'\n"
                "  (none | cold | cold_hdm | dcoh_warm[:nc|shared|owned]\n"
                "   | host_dirty:<cpu> | host_shared:<cpu> | host_llc:<cpu>\n"
                "   | host_dirty_evict:<cpu> | host_dirty_shard:<k>:<c0,c1,...>\n"
                "   | host_dirty_split:<k>:<c0,c1,...>\n"
                "   | host_clean_split:<k>:<c0,c1,...>\n"
                "   | host_llc_split:<k>:<c0,c1,...>\n"
                "   | host_shared_multi:<c0,c1,...>)\n", setup);
        return -1;
    }
    hc.window_bytes = window_bytes;
    hc.cap_bytes    = cap_bytes;

    bw_holder_t *hold = bw_holder_start(buf, &hc);
    if (!hold) {
        fprintf(stderr, "bw_setup_state(%s): holder start failed\n", setup);
        return -1;
    }
    if (out_holder) *out_holder = hold;
    else            bw_holder_stop(hold);   /* caller does not want to keep it */
    return 0;
}

/* ======================================================================== *
 *  (C) Streaming kernels                                                    *
 * ======================================================================== */

#pragma GCC push_options
#pragma GCC target("avx2,clflushopt")

/* Invalidate @bytes starting at @p from EVERY cache in the coherence domain.
 *
 * CLFLUSHOPT rather than CLFLUSH: CLFLUSH is ordered against every other
 * CLFLUSH, so a 256 MiB window would retire one line at a time. CLFLUSHOPT is
 * only ordered by a fence, which is why the whole slice is flushed and then
 * fenced once. On a clean line this issues no writeback, so the flush phase
 * adds no read/write traffic of its own to the memory under test — it only
 * removes the copies. */
static inline void bw_flush_range(char *p, size_t bytes)
{
    for (size_t off = 0; off < bytes; off += BW_LINE)
        _mm_clflushopt(p + off);
}

int bw_host_invalidate(const bw_buf_t *buf)
{
    if (!buf || !buf->chunks || buf->nchunks <= 0) return -1;
    for (int c = 0; c < buf->nchunks; c++)
        bw_flush_range((char *)buf->chunks[c].virt, buf->chunks[c].bytes);
    _mm_sfence();
    return 0;
}

/* 4 KiB of aligned 32 B loads into four independent accumulator chains. Four
 * chains (not one) so the add dependency chain never gates the load stream. */
static inline void bw_blk_read(const char *p, __m256i *acc)
{
    const __m256i *v = (const __m256i *)p;
    for (unsigned i = 0; i < BW_BLK / BW_VEC; i += 4) {
        acc[0] = _mm256_add_epi64(acc[0], _mm256_load_si256(v + i + 0));
        acc[1] = _mm256_add_epi64(acc[1], _mm256_load_si256(v + i + 1));
        acc[2] = _mm256_add_epi64(acc[2], _mm256_load_si256(v + i + 2));
        acc[3] = _mm256_add_epi64(acc[3], _mm256_load_si256(v + i + 3));
    }
}

/* 4 KiB of aligned 32 B stores. Non-temporal stores are write-combining and
 * weakly ordered, so each block ends with SFENCE to retire its WC buffers
 * before the next block starts filling them. The asm barrier stops gcc from
 * recognising the constant-store loop and calling memset instead — that would
 * silently change the store type being measured. */
static inline void bw_blk_write(char *p, __m256i val, int nt, int payload)
{
    __m256i *v = (__m256i *)p;
    if (nt && payload == 32) {
        /* One low-half store per distinct 64 B line. Never fill the high half. */
        for (unsigned i = 0; i < BW_BLK / BW_VEC; i += 2)
            _mm256_stream_si256(v + i, val);
    } else if (nt) {
        for (unsigned i = 0; i < BW_BLK / BW_VEC; i += 4) {
            _mm256_stream_si256(v + i + 0, val);
            _mm256_stream_si256(v + i + 1, val);
            _mm256_stream_si256(v + i + 2, val);
            _mm256_stream_si256(v + i + 3, val);
        }
    } else {
        for (unsigned i = 0; i < BW_BLK / BW_VEC; i += 4) {
            _mm256_store_si256(v + i + 0, val);
            _mm256_store_si256(v + i + 1, val);
            _mm256_store_si256(v + i + 2, val);
            _mm256_store_si256(v + i + 3, val);
        }
    }
    __asm__ __volatile__("" ::: "memory");
}

static void *bw_stream_fn(void *argp)
{
    bw_worker_t *w = argp;
    bw_pin_and_ramp(w->cpu);

    __m256i acc[4];
    acc[0] = acc[1] = acc[2] = acc[3] = _mm256_setzero_si256();
    const __m256i pat = _mm256_set1_epi64x((long long)0xBEEFBEEFBEEFBEEFULL);

    w->ready = 1;
    while (!w->ctl->go) _mm_pause();

    uint64_t blocks = 0;
    const bw_ctl_t *ctl = w->ctl;
    /* A worker with no slice (buffer smaller than nthreads blocks) must not
     * spin hot on the shared stop line — that is pure coherence noise in the
     * middle of somebody else's measurement. */
    if (w->nsegs == 0) { while (!ctl->stop) _mm_pause(); goto done; }
    while (!ctl->stop) {
        uint64_t pass_blocks = 0;
        for (int s = 0; s < w->nsegs; s++) {
            char  *p = w->segs[s].p;
            size_t n = w->segs[s].bytes / BW_BLK;
            for (size_t b = 0; b < n; b++, p += BW_BLK) {
                /* One poll per 4 KiB: frequent enough to stop within ~a
                 * microsecond of the deadline, rare enough not to matter. */
                if (ctl->stop) goto done;
                if (w->is_write) {
                    bw_blk_write(p, pat, w->use_nt, w->nt_payload_bytes);
                    if (w->use_nt && ((pass_blocks + 1) * BW_BLK) %
                            w->nt_fence_bytes == 0)
                        _mm_sfence();
                }
                else             bw_blk_read(p, acc);
                blocks++;
                pass_blocks++;
            }
        }
        if (w->is_write && w->use_nt)
            _mm_sfence();
    }
done:
    acc[0] = _mm256_add_epi64(acc[0], acc[1]);
    acc[2] = _mm256_add_epi64(acc[2], acc[3]);
    acc[0] = _mm256_add_epi64(acc[0], acc[2]);
    g_bw_sink = (uint64_t)_mm256_extract_epi64(acc[0], 0)
              + (uint64_t)_mm256_extract_epi64(acc[0], 1)
              + (uint64_t)_mm256_extract_epi64(acc[0], 2)
              + (uint64_t)_mm256_extract_epi64(acc[0], 3);
    w->blocks = blocks;
    return NULL;
}

/* Cold-pass worker. Executes whatever phase the parent publishes, exactly once
 * each, and then waits. Odd phase = flush my slice, even phase = walk it once.
 *
 * The worker never decides when a phase starts, and never runs two phases
 * back to back on its own: without that, workers drift out of step and a
 * "2-thread" timed pass silently becomes one thread reading while the other
 * flushes. Keeping all workers inside the same phase is the entire reason the
 * measured concurrency equals the requested thread count. */
static void *bw_stream_cold_fn(void *argp)
{
    bw_worker_t *w = argp;
    bw_pin_and_ramp(w->cpu);

    __m256i acc[4];
    acc[0] = acc[1] = acc[2] = acc[3] = _mm256_setzero_si256();
    const __m256i pat = _mm256_set1_epi64x((long long)0xBEEFBEEFBEEFBEEFULL);

    w->ready = 1;
    while (!w->ctl->go) _mm_pause();

    const bw_ctl_t *ctl = w->ctl;
    uint64_t blocks = 0;
    unsigned seen = 0;

    for (;;) {
        unsigned ph;
        while ((ph = ctl->phase) == seen) {
            if (ctl->stop) goto done;
            _mm_pause();
        }
        if (ctl->stop) break;

        if (ph & 1u) {
            /* A WRITE pass already ends with the window invalidated, so this
             * phase would flush lines that are not there — pure issue cost
             * (measured 0.4-0.6 s per 3 s wall on a 512 MiB window) inflating
             * the wall that the iMC counters bracket, and with it every
             * per-op witness. Writes therefore flush only ONCE, to make round
             * 1 cold like the rest; reads need it every round. */
            if (!w->is_write || ph == 1u) {
                for (int s = 0; s < w->nsegs; s++)
                    bw_flush_range(w->segs[s].p, w->segs[s].bytes);
                _mm_sfence();
            }
        } else {
            /* Time MY pass, not the barrier span. The parent's number is
             * paced by the slowest worker; this one is not, and the ratio is
             * what tells a real memory limit from lockstep skew. */
            double w0 = bw_now_s();
            uint64_t pass_blocks = 0;
            for (int s = 0; s < w->nsegs; s++) {
                char  *p = w->segs[s].p;
                size_t n = w->segs[s].bytes / BW_BLK;
                for (size_t b = 0; b < n; b++, p += BW_BLK) {
                    if (w->is_write) {
                        bw_blk_write(p, pat, w->use_nt, w->nt_payload_bytes);
                        if (w->use_nt && ((pass_blocks + 1) * BW_BLK) %
                                w->nt_fence_bytes == 0)
                            _mm_sfence();
                    }
                    else             bw_blk_read(p, acc);
                    blocks++;
                    pass_blocks++;
                }
            }
            if (w->is_write && w->use_nt)
                _mm_sfence();
            /* WRITES: the write-back is INSIDE the timed pass, and it has to
             * be. A cacheable store to a flushed line is an RFO — it fetches
             * the line and leaves it dirty IN CACHE. Timing only the store
             * loop would therefore measure the read leg plus a store buffer,
             * and charge the actual memory write to the next (untimed) flush
             * phase. Ending the pass with CLFLUSHOPT + SFENCE makes the timed
             * section the whole memory round trip the store implies: one line
             * read in, one line written back, both counted.
             *
             * Under --nt there is nothing to write back — the stream stores
             * went straight to memory and never allocated — so the flush is
             * skipped entirely. It is not free and it is not part of a write:
             * with it, the arm read 51.6 GiB/s and 1.01 read-CAS per op; the
             * same cell with a plain hot stream reads 88.2 and 0.008. Which
             * also means the NT arm NEVER NEEDED --cold-pass: an NT store
             * cannot be served by cache, so its hot number was already a
             * memory number (witness: cas_wr = 1.000/op even on a 2 MiB
             * window). Cold-pass earns its keep only where cache can serve
             * the arm. */
            if (w->is_write && !w->use_nt) {
                for (int s = 0; s < w->nsegs; s++)
                    bw_flush_range(w->segs[s].p, w->segs[s].bytes);
                _mm_sfence();
            }
            w->busy_s += bw_now_s() - w0;
        }
        seen = ph;
        /* Publish only after the phase is really over. x86 retires in order,
         * so a store that is visible implies every earlier load has returned
         * its data; this barrier stops the COMPILER from sinking work past
         * the publish, which would end the parent's timer early. Ordering the
         * block count BEFORE done_phase is what lets warm_pass snapshot it. */
        w->blocks = blocks;
        __asm__ __volatile__("" ::: "memory");
        w->done_phase = ph;
    }
done:
    acc[0] = _mm256_add_epi64(acc[0], acc[1]);
    acc[2] = _mm256_add_epi64(acc[2], acc[3]);
    acc[0] = _mm256_add_epi64(acc[0], acc[2]);
    g_bw_sink = (uint64_t)_mm256_extract_epi64(acc[0], 0)
              + (uint64_t)_mm256_extract_epi64(acc[0], 1)
              + (uint64_t)_mm256_extract_epi64(acc[0], 2)
              + (uint64_t)_mm256_extract_epi64(acc[0], 3);
    w->blocks = blocks;
    return NULL;
}

#pragma GCC pop_options

/**
 * Slicing policy: the chunk list is treated as one concatenated byte stream,
 * cut into 4 KiB blocks, and split into @nthreads CONSECUTIVE, equal-sized
 * runs of blocks. A run is then materialised as a list of segments so that no
 * single segment ever crosses a chunk boundary — a thread whose run spans a
 * boundary walks two pointers instead of one, rather than walking off the end
 * of a chunk. Every block is owned by exactly one thread.
 *
 * This covers both regimes with one rule: with nchunks >= nthreads a thread
 * gets whole chunks (plus at most one partial chunk at each end of its run);
 * with nchunks < nthreads the big chunks get split evenly. All chunks are on
 * the same NUMA node by construction (bw_alloc binds one node), so a run that
 * spans a chunk boundary cannot change a thread's memory locality.
 *
 * A sub-4-KiB tail at the end of a chunk is not streamed and not counted.
 *
 * Returns the segment count written, or -1 on error.
 */
static int bw_build_segs(const bw_buf_t *buf, int nthreads,
                         bw_seg_t *segs, int max_segs,
                         int *seg_first, int *seg_count)
{
    uint64_t total_blk = 0;
    for (int c = 0; c < buf->nchunks; c++)
        total_blk += buf->chunks[c].bytes / BW_BLK;
    if (total_blk == 0) {
        fprintf(stderr, "bw_host_stream: buffer holds no whole %u B block\n", BW_BLK);
        return -1;
    }
    if (total_blk < (uint64_t)nthreads)
        fprintf(stderr, "WARN bw_host_stream: %llu blocks for %d threads; "
                "some threads will idle\n", (unsigned long long)total_blk, nthreads);

    uint64_t per = total_blk / (uint64_t)nthreads;
    uint64_t rem = total_blk % (uint64_t)nthreads;

    int ci = 0;                 /* current chunk                              */
    uint64_t cblk = 0;          /* blocks already handed out from chunk ci    */
    int ns = 0;

    for (int t = 0; t < nthreads; t++) {
        uint64_t need = per + ((uint64_t)t < rem ? 1u : 0u);
        seg_first[t] = ns;
        seg_count[t] = 0;
        while (need > 0) {
            while (ci < buf->nchunks &&
                   cblk >= buf->chunks[ci].bytes / BW_BLK) { ci++; cblk = 0; }
            if (ci >= buf->nchunks) break;          /* cannot happen; be safe */
            uint64_t avail = buf->chunks[ci].bytes / BW_BLK - cblk;
            uint64_t take  = (avail < need) ? avail : need;
            if (ns >= max_segs) {
                fprintf(stderr, "bw_host_stream: segment table overflow\n");
                return -1;
            }
            char *base = (char *)buf->chunks[ci].virt + cblk * BW_BLK;
            if (((uintptr_t)base & (BW_VEC - 1)) != 0) {
                fprintf(stderr, "bw_host_stream: slice base %p is not %u B "
                        "aligned; AVX2 aligned access would fault\n",
                        (void *)base, BW_VEC);
                return -1;
            }
            segs[ns].p     = base;
            segs[ns].bytes = (size_t)take * BW_BLK;
            ns++; seg_count[t]++;
            cblk += take; need -= take;
        }
    }
    return ns;
}

/* Materialise global block range [a, b) of the chunk list as segments, none
 * crossing a chunk boundary. Returns segments written, or -1 on overflow /
 * misalignment. Shared by the split and share-window builders. */
static int bw_segs_for_range(const bw_buf_t *buf, uint64_t a, uint64_t b,
                             bw_seg_t *segs, int max_segs, int ns)
{
    uint64_t goff = 0;                      /* first block of chunk c        */
    for (int c = 0; c < buf->nchunks && goff < b; c++) {
        uint64_t nblk = buf->chunks[c].bytes / BW_BLK;
        uint64_t lo = a > goff ? a : goff;
        uint64_t hi = b < goff + nblk ? b : goff + nblk;
        if (hi > lo) {
            if (ns >= max_segs) {
                fprintf(stderr, "bw_host_stream: segment table overflow\n");
                return -1;
            }
            char *base = (char *)buf->chunks[c].virt + (lo - goff) * BW_BLK;
            if (((uintptr_t)base & (BW_VEC - 1)) != 0) {
                fprintf(stderr, "bw_host_stream: slice base %p is not %u B "
                        "aligned; AVX2 aligned access would fault\n",
                        (void *)base, BW_VEC);
                return -1;
            }
            segs[ns].p     = base;
            segs[ns].bytes = (size_t)(hi - lo) * BW_BLK;
            ns++;
        }
        goff += nblk;
    }
    return ns;
}

/**
 * Share-window policy (bw_host_cfg_t.share_window): every thread gets the
 * WHOLE window, as the block range [r_t, total) followed by [0, r_t) with
 * r_t = t * total / nthreads, so thread t starts one nthreads-th of the way
 * further around the window than thread t-1. The worker loops over its
 * segment list, which makes each thread cycle the full window from its own
 * phase. Returns the segment count written, or -1 on error.
 */
static int bw_build_segs_shared(const bw_buf_t *buf, int nthreads,
                                bw_seg_t *segs, int max_segs,
                                int *seg_first, int *seg_count)
{
    uint64_t total_blk = 0;
    for (int c = 0; c < buf->nchunks; c++)
        total_blk += buf->chunks[c].bytes / BW_BLK;
    if (total_blk == 0) {
        fprintf(stderr, "bw_host_stream: buffer holds no whole %u B block\n", BW_BLK);
        return -1;
    }
    int ns = 0;
    for (int t = 0; t < nthreads; t++) {
        uint64_t rot = total_blk * (uint64_t)t / (uint64_t)nthreads;
        seg_first[t] = ns;
        int n1 = bw_segs_for_range(buf, rot, total_blk, segs, max_segs, ns);
        if (n1 < 0) return -1;
        int n2 = bw_segs_for_range(buf, 0, rot, segs, max_segs, n1);
        if (n2 < 0) return -1;
        seg_count[t] = n2 - ns;
        ns = n2;
    }
    return ns;
}

/* ======================================================================== *
 *  The WINDOWED cold loop (ds 2026-09-11-cold-read-window §5.1)             *
 * ======================================================================== */

/* Idle gap on the conductor. 0 us makes no call at all, so a zero-length
 * tail costs nothing beyond its two timestamps. */
static void bw_idle_us(int us)
{
    if (us <= 0) return;
    struct timespec ts = {
        .tv_sec  = us / 1000000,
        .tv_nsec = (long)(us % 1000000) * 1000L,
    };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static void bw_spin_until(double t)
{
    while (bw_now_s() < t) _mm_pause();
}

/* One boundary: the caller's hook, and how long it took. The workers are
 * parked on both sides of every boundary, so whatever the hook does -- 32
 * perf ioctls, a snapshot -- happens with no worker traffic in flight except
 * what the previous segment left behind. */
static double bw_cold_edge(const bw_host_cfg_t *cfg, int k, int idle,
                           uint64_t r)
{
    if (!cfg->cold_edge) return 0.0;
    double a = bw_now_s();
    cfg->cold_edge(cfg->cold_ctx, k, idle, r);
    return bw_now_s() - a;
}

/* Publish @ph and wait until every worker has finished it. */
static void bw_cold_conduct(bw_ctl_t *ctl, bw_worker_t *w, int nt, unsigned ph)
{
    ctl->phase = ph;
    for (int i = 0; i < nt; i++)
        while (w[i].done_phase != ph) _mm_pause();
}

static uint64_t bw_cold_blocks(const bw_worker_t *w, int nt)
{
    uint64_t s = 0;
    for (int i = 0; i < nt; i++) s += w[i].blocks;
    return s;
}

/* One WORK round: FLUSH, FLUSH_TAIL, READ, READ_TAIL, with a boundary before
 * each and one after the last. @hooks = 0 for the discarded warm-up, which
 * runs the same segments and calls nothing. @blk_prev carries the all-worker
 * block total from round to round, so nothing is read before the READ
 * release; the new total is read after boundary 4, outside every window --
 * even the cycle one, which boundary 4 closes. */
/* The two idle gaps round @r asks for. Under cold_alt_on (ds §4 B2) every odd
 * round takes the alternative values; the same parity rule holds for the
 * warm-up, WORK and IDLE rounds, and bw_coldwin splits its accumulators by
 * exactly this parity. */
static void bw_cold_gaps(const bw_host_cfg_t *cfg, uint64_t r,
                         bw_cold_round_t *rec)
{
    const int alt = cfg->cold_alt_on && (r & 1u);
    rec->settle_us = alt ? cfg->cold_alt_settle_us : cfg->cold_settle_us;
    rec->drain_us  = alt ? cfg->cold_alt_drain_us  : cfg->cold_read_drain_us;
}

static void bw_cold_work_round(const bw_host_cfg_t *cfg, bw_ctl_t *ctl,
                               bw_worker_t *w, int nt, unsigned *ph, int hooks,
                               uint64_t r, double t0, uint64_t *blk_prev,
                               bw_cold_round_t *rec)
{
    memset(rec, 0, sizeof(*rec));
    rec->round = r;
    bw_cold_gaps(cfg, r, rec);

    rec->edge_s[0] = hooks ? bw_cold_edge(cfg, 0, 0, r) : 0.0;
    rec->seg_t0[BW_COLD_SEG_FLUSH] = bw_now_s() - t0;
    bw_cold_conduct(ctl, w, nt, ++*ph);                     /* odd  -> FLUSH */
    rec->seg_t1[BW_COLD_SEG_FLUSH] = bw_now_s() - t0;

    rec->edge_s[1] = hooks ? bw_cold_edge(cfg, 1, 0, r) : 0.0;
    rec->seg_t0[BW_COLD_SEG_FLUSH_TAIL] = bw_now_s() - t0;
    bw_idle_us(rec->settle_us);
    rec->seg_t1[BW_COLD_SEG_FLUSH_TAIL] = bw_now_s() - t0;

    rec->edge_s[2] = hooks ? bw_cold_edge(cfg, 2, 0, r) : 0.0;
    rec->seg_t0[BW_COLD_SEG_READ] = bw_now_s() - t0;
    bw_cold_conduct(ctl, w, nt, ++*ph);                     /* even -> READ  */
    rec->seg_t1[BW_COLD_SEG_READ] = bw_now_s() - t0;

    rec->edge_s[3] = hooks ? bw_cold_edge(cfg, 3, 0, r) : 0.0;
    rec->seg_t0[BW_COLD_SEG_READ_TAIL] = bw_now_s() - t0;
    bw_idle_us(rec->drain_us);
    rec->seg_t1[BW_COLD_SEG_READ_TAIL] = bw_now_s() - t0;

    rec->edge_s[4] = hooks ? bw_cold_edge(cfg, 4, 0, r) : 0.0;
    uint64_t blk = bw_cold_blocks(w, nt);
    rec->read_blocks = blk - *blk_prev;
    *blk_prev = blk;
}

/* One IDLE replay round: the same five boundaries and the same hook calls
 * (idle = 1), no worker released. FLUSH and READ are held for the WORK means
 * by spinning on the clock, the way the conductor spins on the done flags in
 * a WORK round; the tails sleep exactly as they do there. */
static void bw_cold_idle_round(const bw_host_cfg_t *cfg, uint64_t r, double t0,
                               double flush_s, double read_s,
                               bw_cold_round_t *rec)
{
    memset(rec, 0, sizeof(*rec));
    rec->round = r;
    rec->idle  = 1;
    bw_cold_gaps(cfg, r, rec);
    double a;

    rec->edge_s[0] = bw_cold_edge(cfg, 0, 1, r);
    a = bw_now_s();
    rec->seg_t0[BW_COLD_SEG_FLUSH] = a - t0;
    bw_spin_until(a + flush_s);
    rec->seg_t1[BW_COLD_SEG_FLUSH] = bw_now_s() - t0;

    rec->edge_s[1] = bw_cold_edge(cfg, 1, 1, r);
    rec->seg_t0[BW_COLD_SEG_FLUSH_TAIL] = bw_now_s() - t0;
    bw_idle_us(rec->settle_us);
    rec->seg_t1[BW_COLD_SEG_FLUSH_TAIL] = bw_now_s() - t0;

    rec->edge_s[2] = bw_cold_edge(cfg, 2, 1, r);
    a = bw_now_s();
    rec->seg_t0[BW_COLD_SEG_READ] = a - t0;
    bw_spin_until(a + read_s);
    rec->seg_t1[BW_COLD_SEG_READ] = bw_now_s() - t0;

    rec->edge_s[3] = bw_cold_edge(cfg, 3, 1, r);
    rec->seg_t0[BW_COLD_SEG_READ_TAIL] = bw_now_s() - t0;
    bw_idle_us(rec->drain_us);
    rec->seg_t1[BW_COLD_SEG_READ_TAIL] = bw_now_s() - t0;

    rec->edge_s[4] = bw_cold_edge(cfg, 4, 1, r);
}

/* Sum one round's segments and hook time into @seg_s / *@edge_s. */
static void bw_cold_tally(const bw_cold_round_t *rec, double *seg_s,
                          double *edge_s)
{
    for (int k = 0; k < BW_COLD_NSEG; k++)
        seg_s[k] += rec->seg_t1[k] - rec->seg_t0[k];
    for (int k = 0; k < BW_COLD_NBOUND; k++)
        *edge_s += rec->edge_s[k];
}

int bw_host_stream(const bw_buf_t *buf, const bw_host_cfg_t *cfg,
                   bw_host_res_t *out)
{
    if (!buf || buf->nchunks <= 0 || !cfg || !out ||
        cfg->nthreads <= 0 || !cfg->cpus) {
        fprintf(stderr, "bw_host_stream: bad arguments\n");
        return -1;
    }
    if (cfg->share_window && (cfg->cold_pass || cfg->warm_pass)) {
        fprintf(stderr, "bw_host_stream: share_window cannot be combined with "
                "cold_pass or warm_pass (they flush / rebuild per slice, and "
                "under share_window every worker's slice is the same lines)\n");
        return -1;
    }
    /* warm_pass is paced by ROUNDS, not by a wall budget, so it is the one
     * mode that does not need a duration. Every other mode does. */
    if (!cfg->warm_pass && cfg->duration_ms <= 0) {
        fprintf(stderr, "bw_host_stream: --duration-ms must be > 0\n");
        return -1;
    }
    if (cfg->cold_pass && cfg->warm_pass) {
        fprintf(stderr, "bw_host_stream: cold_pass and warm_pass are the two "
                "halves of one choice (source = memory / source = another "
                "core); they cannot both be set\n");
        return -1;
    }
    if (cfg->warm_pass && (!cfg->round_setup || cfg->warm_rounds < 1)) {
        fprintf(stderr, "bw_host_stream: warm_pass needs round_setup and "
                "warm_rounds >= 1\n");
        return -1;
    }
    /* The windowed cold loop is switched on by any one of its fields, and
     * only under cold_pass: a hot or warm stream has no round to cut. */
    const int windowed = cfg->cold_edge || cfg->cold_round ||
                         cfg->cold_read_drain_us > 0 ||
                         cfg->cold_warmup_ms > 0 || cfg->cold_idle_replay ||
                         cfg->cold_alt_on;
    if (windowed && !cfg->cold_pass) {
        fprintf(stderr, "bw_host_stream: the windowed cold loop (drain, "
                "warm-up, hooks, IDLE replay, paired rounds) needs cold_pass\n");
        return -1;
    }
    if (cfg->cold_read_drain_us < 0 || cfg->cold_warmup_ms < 0 ||
        (cfg->cold_alt_on && (cfg->cold_alt_settle_us < 0 ||
                              cfg->cold_alt_drain_us < 0))) {
        fprintf(stderr, "bw_host_stream: cold_read_drain_us, cold_warmup_ms and "
                "the paired-round gaps must be >= 0\n");
        return -1;
    }
    /* Where the windowed loop's WORK rounds end, so the IDLE replay after them
     * stays out of meas_wall_seconds. < 0 = the end of the call. */
    double t_meas1 = -1.0;
    memset(out, 0, sizeof(*out));
    /* Both round modes are LOCKSTEP: the parent conducts, the workers execute
     * one published phase each and wait. They share the worker function, the
     * parked conductor, the per-worker busy accounting and the short-pass
     * warning; only the untimed half of a round differs. */
    const int lockstep = cfg->cold_pass || cfg->warm_pass;

    /* Window: walk only the first window_bytes of the buffer. Implemented as
     * a clamped VIEW of the chunk list so the slicing/streaming code below is
     * untouched. The window must be whole 4 KiB blocks — the walker neither
     * streams nor counts a sub-block tail, so a ragged window would silently
     * walk less than the row claims. */
    bw_buf_t   view;
    bw_chunk_t vchunks_stack[8];
    bw_chunk_t *vchunks = NULL;
    if (cfg->window_bytes > 0 && cfg->window_bytes < (uint64_t)buf->bytes) {
        if (cfg->window_bytes % BW_BLK) {
            fprintf(stderr, "bw_host_stream: window %" PRIu64 " is not a "
                    "multiple of the %u B walk block\n",
                    cfg->window_bytes, BW_BLK);
            return -1;
        }
        vchunks = ((size_t)buf->nchunks <= sizeof(vchunks_stack) / sizeof(vchunks_stack[0]))
                ? vchunks_stack
                : calloc((size_t)buf->nchunks, sizeof(*vchunks));
        if (!vchunks) {
            fprintf(stderr, "bw_host_stream: out of memory\n");
            return -1;
        }
        uint64_t left = cfg->window_bytes;
        int nc = 0;
        for (int ci = 0; ci < buf->nchunks && left > 0; ci++) {
            vchunks[nc] = buf->chunks[ci];
            if ((uint64_t)vchunks[nc].bytes > left)
                vchunks[nc].bytes = (size_t)left;
            left -= vchunks[nc].bytes;
            nc++;
        }
        view          = *buf;
        view.chunks   = vchunks;
        view.nchunks  = nc;
        view.bytes    = (size_t)(cfg->window_bytes - left);
        buf = &view;
    }

    const int nt = cfg->nthreads;
    /* Split: each thread boundary can split at most one chunk, so the segment
     * count is bounded by nchunks + nthreads. Share: every thread carries the
     * whole chunk list plus at most two partial chunks at its rotation. */
    const int max_segs = cfg->share_window ? nt * (buf->nchunks + 2)
                                           : buf->nchunks + nt + 1;

    bw_seg_t   *segs  = calloc((size_t)max_segs, sizeof(*segs));
    int        *first = calloc((size_t)nt, sizeof(*first));
    int        *cnt   = calloc((size_t)nt, sizeof(*cnt));
    pthread_t  *th    = calloc((size_t)nt, sizeof(*th));
    bw_worker_t *w    = aligned_alloc(64, (size_t)nt * sizeof(*w));
    if (!segs || !first || !cnt || !th || !w) {
        fprintf(stderr, "bw_host_stream: out of memory\n");
        free(segs); free(first); free(cnt); free(th); free(w);
        if (vchunks && vchunks != vchunks_stack) free(vchunks);
        return -1;
    }
    memset(w, 0, (size_t)nt * sizeof(*w));

    int rc = -1;
    if ((cfg->share_window
            ? bw_build_segs_shared(buf, nt, segs, max_segs, first, cnt)
            : bw_build_segs(buf, nt, segs, max_segs, first, cnt)) < 0)
        goto out_free;

    bw_calibrate_once();

    bw_ctl_t ctl;
    memset(&ctl, 0, sizeof(ctl));

    int started = 0;
    for (int i = 0; i < nt; i++) {
        w[i].segs     = segs + first[i];
        w[i].nsegs    = cnt[i];
        w[i].cpu      = cfg->cpus[i];
        w[i].is_write = cfg->is_write;
        w[i].use_nt   = cfg->use_nt;
        w[i].nt_fence_bytes = cfg->nt_fence_bytes ? cfg->nt_fence_bytes : BW_BLK;
        w[i].nt_payload_bytes = cfg->nt_payload_bytes ? cfg->nt_payload_bytes : 64;
        w[i].ctl        = &ctl;
        w[i].ready      = 0;
        w[i].blocks     = 0;
        w[i].done_phase = 0;
        w[i].busy_s     = 0.0;
        int e = pthread_create(&th[i], NULL,
                               lockstep ? bw_stream_cold_fn : bw_stream_fn,
                               &w[i]);
        if (e != 0) {
            fprintf(stderr, "bw_host_stream: pthread_create %d: %s\n", i, strerror(e));
            break;
        }
        started++;
    }
    if (started != nt) {
        /* Release whatever did start: they are parked on the go flag. */
        ctl.stop = 1; ctl.go = 1;
        for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
        goto out_free;
    }

    /* Every worker has pinned AND ramped before the clock starts, so the ramp
     * (up to ~6 s of PCU wait per core) is outside the measured interval. */
    for (int i = 0; i < nt; i++)
        while (!w[i].ready) _mm_pause();

    if (freqpin_count() < nt)
        fprintf(stderr, "note: cpufreq pin covers %d of %d worker cpus "
                "(freqpin tracks a fixed maximum); all workers ran the load "
                "ramp, which is what holds the P-state during the run\n",
                freqpin_count(), nt);

    double read_s = 0.0, flush_s = 0.0;
    uint64_t rounds = 0;

    cpu_set_t saved_aff;
    int cond_cpu = -1;
    int parked = lockstep
               ? bw_park_parent(cfg->cpus, nt, &saved_aff, &cond_cpu,
                                cfg->cond_cpu_want) : -1;
    if (lockstep && cfg->cond_cpu_want > 0 && parked != 0) {
        /* An explicit request that could not be honoured is a refusal, not a
         * fallback: the caller named that core to keep the conductor off the
         * other actor, and running anyway would produce a row that looks fine
         * and measures the collision. */
        fprintf(stderr, "bw_host_stream: --conductor-cpu %d could not be "
                "honoured; refusing rather than running on the wrong core\n",
                cfg->cond_cpu_want);
        ctl.stop = 1; ctl.go = 1;
        for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
        goto out_free;
    }

    int setup_rc = 0;
    uint64_t warm_blk0 = 0;
    double   warm_busy0[BW_HOLD_MAX_CPUS];
    for (int i = 0; i < nt && i < BW_HOLD_MAX_CPUS; i++) warm_busy0[i] = 0.0;

    /* Every worker has pinned AND ramped; the measured region starts here.
     * Re-zero the caller's counters before it, not before the ramp. */
    if (cfg->ready_mark) cfg->ready_mark(cfg->ready_mark_ctx);

    double t0 = bw_now_s();
    /* Where the MEASURED span starts. Moved past the discard warm-up below;
     * everywhere else it is t0, so meas_wall == wall by construction. */
    double t_meas0 = t0;
    ctl.go = 1;
    if (cfg->warm_pass) {
        /* warm_pass: (round_setup, ONE timed pass) x warm_rounds. The worker
         * function is bw_stream_cold_fn unchanged -- publishing only EVEN
         * phases means it only ever runs the read half, so there is one pass
         * loop in this file, not two. The untimed half is the caller's
         * round_setup(), which rebuilds the holder state on cores this stream
         * does not own.
         *
         * Rounds, not a deadline: the corner is consumed by the pass that
         * measures it, so "how many times was it rebuilt and read" is the
         * honest unit and a wall budget would silently vary it. */
        unsigned ph = 0;

        /* Warm-up: the same loop, thrown away. Nothing here is counted, timed
         * or bracketed -- it exists because the package serves the first
         * seconds at a low core and uncore clock, so a short cell started from
         * idle otherwise reports the ramp. */
        if (cfg->warm_warmup_ms > 0) {
            const double wdl = t0 + (double)cfg->warm_warmup_ms / 1e3;
            while (bw_now_s() < wdl) {
                if (cfg->round_setup(cfg->round_setup_ctx) != 0) {
                    fprintf(stderr, "bw_host_stream: round_setup failed in "
                            "warm-up\n");
                    setup_rc = -1;
                    break;
                }
                ph += 2;                            /* even -> READ only */
                ctl.phase = ph;
                for (int i = 0; i < nt; i++)
                    while (w[i].done_phase != ph) _mm_pause();
            }
            /* Discard what the warm-up did by remembering where it left the
             * counters; the totals below are taken relative to this point.
             * The wall clock needs the same treatment for the same reason --
             * a 3 s warm-up in front of a 0.4 s measurement would otherwise
             * dominate the end-to-end frame the caller reports. */
            for (int i = 0; i < nt; i++) {
                warm_blk0 += w[i].blocks;
                if (i < BW_HOLD_MAX_CPUS) warm_busy0[i] = w[i].busy_s;
            }
            t_meas0 = bw_now_s();
        }

        for (uint64_t r = 0; r < cfg->warm_rounds && setup_rc == 0; r++) {
            double a = bw_now_s();
            if (cfg->round_setup(cfg->round_setup_ctx) != 0) {
                fprintf(stderr, "bw_host_stream: round_setup failed on "
                        "round %" PRIu64 "\n", r);
                setup_rc = -1;
                break;
            }
            double b0 = bw_now_s();

            /* The mark brackets THIS PASS ONLY. The rebuild above is real
             * DRAM-touching work by the holder, and one bracket around the
             * whole loop would charge R rounds of it to the stream.
             *
             * The mark itself is OUTSIDE the timed span, on both sides. It is
             * not free -- reading the iMC is one perf read() per channel per
             * event, tens of microseconds on this 8-channel part -- and a pass
             * here is a few hundred microseconds, so timing the mark with the
             * pass would depress the rate by a double-digit percentage. It was
             * measured doing exactly that before this split: skew 0.47, i.e.
             * the workers were busy for less than half of a "timed" span that
             * was mostly a counter read. Its cost is charged to the untimed
             * half, where the wall clock still accounts for it. */
            if (cfg->round_mark) cfg->round_mark(cfg->round_mark_ctx, 1);
            double b = bw_now_s();

            ph += 2;                                /* even -> READ only */
            ctl.phase = ph;
            for (int i = 0; i < nt; i++)
                while (w[i].done_phase != ph) _mm_pause();
            double c = bw_now_s();

            if (cfg->round_mark) cfg->round_mark(cfg->round_mark_ctx, 0);
            double d = bw_now_s();

            flush_s += (b0 - a) + (b - b0) + (d - c);  /* the untimed half  */
            read_s  += c - b;
            rounds++;
        }
        ctl.stop = 1;
        ctl.phase = ++ph;   /* release any worker parked on the phase spin */
    } else if (!cfg->cold_pass) {
        bw_sleep_ms(cfg->duration_ms);
        ctl.stop = 1;
    } else if (!windowed) {
        /* Conduct (flush, one timed pass) rounds until the WALL budget is
         * spent. The flush is real work and it is charged to the wall clock,
         * not to the rate: only the pass phases are summed into read_s, so
         * bytes/read_s is the rate at which memory served the pass — which is
         * the whole point of the mode.
         *
         * A round is never cut short. The deadline is tested between rounds,
         * so every counted block belongs to a pass that completed with all
         * @nt workers inside it. */
        const double deadline = t0 + (double)cfg->duration_ms / 1e3;
        unsigned ph = 0;
        for (;;) {
            double a = bw_now_s();
            if (a >= deadline && rounds > 0) break;

            ctl.phase = ++ph;                       /* odd  -> FLUSH */
            for (int i = 0; i < nt; i++)
                while (w[i].done_phase != ph) _mm_pause();

            /* Optional settle. SFENCE retires the CLFLUSHOPTs; it does not
             * prove the uncore drained them, and the flush phase is
             * measurably busy at the memory controller. Any leak into the
             * timed pass would depress the rate, so raising this and watching
             * the rate is how that is falsified. */
            if (cfg->cold_settle_us > 0) {
                struct timespec ts = {
                    .tv_sec  = cfg->cold_settle_us / 1000000,
                    .tv_nsec = (long)(cfg->cold_settle_us % 1000000) * 1000L,
                };
                nanosleep(&ts, NULL);
            }
            double b = bw_now_s();

            ctl.phase = ++ph;                       /* even -> READ  */
            for (int i = 0; i < nt; i++)
                while (w[i].done_phase != ph) _mm_pause();
            double c = bw_now_s();

            flush_s += b - a;      /* the settle is untimed work, not rate  */
            read_s  += c - b;
            rounds++;
        }
        ctl.stop = 1;
        ctl.phase = ++ph;   /* release any worker parked on the phase spin */
    } else {
        /* THE WINDOWED COLD LOOP (ds 2026-09-11-cold-read-window §5.1): the
         * same (flush, one pass) round, cut into four segments with a
         * boundary hook between each, so the caller can count ONE segment of
         * EVERY round instead of the whole call. The branch above stays
         * verbatim for every caller that sets none of the new fields.
         *
         * Three additions, each for a gate:
         *   READ_TAIL (cold_read_drain_us), so a completion that lands after
         *     the read barrier has a window of its own instead of leaking into
         *     the next flush (ds §4 B);
         *   a discarded warm-up (cold_warmup_ms) of the SAME rounds, so the
         *     allocation's initialising writes and the first round's residue
         *     are outside every window (ds §3);
         *   an IDLE replay through the SAME boundaries (cold_idle_replay), so
         *     the ambient subtraction pays for the hooks too (ds §4). */
        uint64_t blk_round = 0;
        for (int i = 0; i < nt; i++)
            for (int s = 0; s < w[i].nsegs; s++)
                blk_round += w[i].segs[s].bytes / BW_BLK;
        out->cold_windowed = 1;
        out->cold_blocks_per_round = blk_round;

        unsigned ph = 0;
        uint64_t blk_prev = 0;
        bw_cold_round_t rec;

        if (cfg->cold_warmup_ms > 0) {
            const double wdl = t0 + (double)cfg->cold_warmup_ms / 1e3;
            uint64_t wr = 0;
            while (bw_now_s() < wdl)
                bw_cold_work_round(cfg, &ctl, w, nt, &ph, 0, wr++, t0,
                                   &blk_prev, &rec);
            /* Same discard as warm_pass: remember where the warm-up left the
             * counts and the clock, and measure from there. */
            for (int i = 0; i < nt; i++) {
                warm_blk0 += w[i].blocks;
                if (i < BW_HOLD_MAX_CPUS) warm_busy0[i] = w[i].busy_s;
            }
            t_meas0 = bw_now_s();
            out->cold_warmup_rounds = wr;
            out->cold_warmup_s = t_meas0 - t0;
        }

        /* WORK: whole rounds until the wall budget, counted from the end of
         * the warm-up, is spent. Tested between rounds, as above. */
        const double deadline = t_meas0 + (double)cfg->duration_ms / 1e3;
        for (;;) {
            if (bw_now_s() >= deadline && rounds > 0) break;
            bw_cold_work_round(cfg, &ctl, w, nt, &ph, 1, rounds, t0,
                               &blk_prev, &rec);
            bw_cold_tally(&rec, out->cold_seg_s, &out->cold_edge_s);
            if (rec.read_blocks != blk_round) out->cold_short_rounds++;
            /* read_s is release -> last worker done of the READ segment, and
             * nothing else; every other part of the round, the hooks
             * included, is the untimed half. */
            const double rd = rec.seg_t1[BW_COLD_SEG_READ] -
                              rec.seg_t0[BW_COLD_SEG_READ];
            read_s  += rd;
            flush_s += rec.edge_s[0] + rec.edge_s[4] - rd +
                       (rec.seg_t1[BW_COLD_SEG_READ_TAIL] -
                        rec.seg_t0[BW_COLD_SEG_FLUSH]);
            rounds++;
            if (cfg->cold_round) cfg->cold_round(cfg->cold_ctx, &rec);
        }
        t_meas1 = bw_now_s();

        if (cfg->cold_idle_replay && rounds > 0) {
            const double mf = out->cold_seg_s[BW_COLD_SEG_FLUSH] / (double)rounds;
            const double mr = out->cold_seg_s[BW_COLD_SEG_READ]  / (double)rounds;
            const double i0 = bw_now_s();
            for (uint64_t r = 0; r < rounds; r++) {
                bw_cold_idle_round(cfg, r, t0, mf, mr, &rec);
                bw_cold_tally(&rec, out->idle_seg_s, &out->idle_edge_s);
                if (cfg->cold_round) cfg->cold_round(cfg->cold_ctx, &rec);
            }
            out->idle_rounds = rounds;
            out->idle_wall_s = bw_now_s() - i0;
        }
        ctl.stop = 1;
        ctl.phase = ++ph;   /* release any worker parked on the phase spin */
    }
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
    double t1 = bw_now_s();
    if (parked == 0) sched_setaffinity(0, sizeof(saved_aff), &saved_aff);

    uint64_t blocks = 0;
    for (int i = 0; i < nt; i++) blocks += w[i].blocks;
    blocks -= warm_blk0;        /* 0 unless a warm-up ran */

    if (lockstep && nt > 0) {
        double sum = 0.0, lo = 0.0, hi = 0.0;
        for (int i = 0; i < nt; i++) {
            double b = w[i].busy_s -
                       (i < BW_HOLD_MAX_CPUS ? warm_busy0[i] : 0.0);
            sum += b;
            if (i == 0 || b < lo) lo = b;
            if (i == 0 || b > hi) hi = b;
        }
        out->busy_mean_s = sum / (double)nt;
        out->busy_min_s  = lo;
        out->busy_max_s  = hi;
        out->cond_cpu    = cond_cpu;
    }

    out->bytes_done    = blocks * (uint64_t)BW_BLK;
    out->seconds       = lockstep ? read_s : (t1 - t0);
    out->wall_seconds  = t1 - t0;
    out->meas_wall_seconds = (t_meas1 > 0.0 ? t_meas1 : t1) - t_meas0;
    out->rounds        = rounds;
    out->flush_seconds = flush_s;
    out->nthreads      = nt;
    rc = setup_rc;

    /* A pass short enough to be barrier-dominated reads LOW, and silently. Say
     * so here rather than letting the sweep publish it: the two barrier
     * releases and the slowest worker's tail are inside the timed section by
     * construction (they are what makes the concurrency real), so they cannot
     * be subtracted out — only outgrown. */
    if (lockstep && rounds > 0) {
        double pass_us = read_s / (double)rounds * 1e6;
        if (pass_us < 50.0)
            fprintf(stderr, "WARN bw_host_stream: %s pass is %.1f us over %d "
                    "threads — barrier overhead is a material share of that; "
                    "the rate is a LOWER bound\n",
                    cfg->warm_pass ? "warm" : "cold", pass_us, nt);
    }

out_free:
    free(segs); free(first); free(cnt); free(th); free(w);
    if (vchunks && vchunks != vchunks_stack) free(vchunks);
    return rc;
}

/* ======================================================================== *
 *  (D) Physical-core CPU selection                                          *
 * ======================================================================== */

/* Parse a sysfs cpu list ("0-31,64-95") into ascending cpu ids. */
static int bw_parse_cpulist(const char *s, int *out, int max)
{
    int n = 0;
    while (*s && n < max) {
        char *end = NULL;
        long a = strtol(s, &end, 10);
        if (end == s) break;
        long b = a;
        s = end;
        if (*s == '-') {
            s++;
            b = strtol(s, &end, 10);
            if (end == s) break;
            s = end;
        }
        for (long v = a; v <= b && n < max; v++) out[n++] = (int)v;
        while (*s == ',' || *s == ' ' || *s == '\n') s++;
    }
    return n;
}

static int bw_read_first_int(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char buf[256];
    int ok = (fgets(buf, sizeof(buf), f) != NULL);
    fclose(f);
    if (!ok) return -1;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) return -1;
    *out = (int)v;
    return 0;
}

int bw_host_default_cpus(int socket, int n, int *out)
{
    if (!out || n <= 0 || socket < 0) return 0;

    char path[192], line[4096];
    int  all[BW_MAX_CPUS];
    int  nall = 0;

    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", socket);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fgets(line, sizeof(line), f)) nall = bw_parse_cpulist(line, all, BW_MAX_CPUS);
        fclose(f);
    }

    int cnt = 0;
    for (int i = 0; i < nall && cnt < n; i++) {
        /* thread_siblings_list names every logical CPU of one physical core,
         * lowest id first. Keeping only the CPUs that head their own list
         * yields exactly one thread per physical core, without assuming any
         * particular enumeration order. An unreadable file (no SMT topology
         * exported) is treated as "this cpu is its own core". */
        int firstsib = all[i];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", all[i]);
        if (bw_read_first_int(path, &firstsib) == 0 && firstsib != all[i]) continue;
        out[cnt++] = all[i];
    }
    if (cnt > 0) return cnt;

    /* Fallback: this machine's fixed layout — 32 physical cores per socket,
     * logical ids 0-31 (socket 0) and 32-63 (socket 1); 64-127 are siblings. */
    fprintf(stderr, "WARN bw_host_default_cpus: sysfs topology for node%d "
            "unreadable; falling back to 32*socket+i\n", socket);
    int lim = (n < 32) ? n : 32;
    for (int i = 0; i < lim; i++) out[i] = 32 * socket + i;
    return lim;
}
