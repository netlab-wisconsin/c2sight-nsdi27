/**
 * File: src/bandwidth/bw_run.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Single-cell driver for the CXL.cache bandwidth harness
 *   (doc/bandwidth_test_plan.md). The Python sweeper spawns one of these per
 *   matrix cell; this process owns the buffer, the stream, the instruments and
 *   the CSV row, so the physical address, the PMON handles and the FPGA driver
 *   all live in one address space.
 *
 *   TWO ACTORS, TWO MEASUREMENT FRAMES — do not mix them:
 *
 *     device  The FPGA traffic generator issues CXL.cache D2H requests.
 *             hw_seconds   = sum(TGEN_LAST_TASK_DONE[63:32]) / 400 MHz. This
 *                            is engine BUSY time only, so complete_mops is the
 *                            honest device service rate.
 *             wall_seconds = host CLOCK_MONOTONIC over the whole stream, so it
 *                            also contains the host's inter-task requeue gaps.
 *             duty = hw_seconds / wall_seconds says how much of the run the
 *             engine actually worked. equiv_gibs is deliberately a WALL-frame
 *             number (what the link delivered end to end); the wall-frame op
 *             rate is reported as mops_wall in notes so both frames are on the
 *             row and nobody has to recompute one from the other.
 *
 *     host    Pinned host threads stream with ordinary loads/stores. The cores
 *             are the engine, so there is no hardware/wall split: duty = 1 and
 *             every rate uses the measured wall seconds.
 *
 *   SAFETY: a device actor reaches HDM only behind --allow-device-hdm, and the
 *   two AXI user bits that describe an HDM request are DERIVED, never parsed.
 *   Both come from one proof — every chunk's PA verified inside the HDM node's
 *   physical window, from the kernel's own memory-block map:
 *     target_hdm (a{r,w}user[5])  misdriving it wedges the DCOH MSHR and only
 *                                 a power cycle recovers it, not even a CXL
 *                                 reset.
 *     d2h_bypass (a{r,w}user[4])  device bias (--device-bias). Wedges nothing,
 *                                 but on a host-attached PA it is meaningless,
 *                                 and the lines it leaves in the DCOH can
 *                                 corrupt HDM coherency unless the cell ends
 *                                 with EXT_FLUSH_DEV — which this binary
 *                                 issues from its out: unwind, on every path.
 *
 *   The three instruments are mutually exclusive on purpose. The TGEN trace
 *   drain and the AXI duty sampler both poll the BAR hard enough to perturb
 *   the stream they are measuring, and either one pollutes a PMON window with
 *   its own MMIO traffic.
 *
 *   PMON follows the repo's established WORK-IDLE method: the measured stream
 *   is the WORK window, then an IDLE window of the SAME wall duration runs
 *   with the buffer still allocated and no traffic, and only NET = WORK - IDLE
 *   is reported. The CSV carries the NET TOTALS (what bw_pmon_map produces);
 *   stdout additionally prints net/completed_ops per-op figures.
 *
 *   Unmeasured numeric CSV fields are written EMPTY, never 0 — a zero would be
 *   indistinguishable from a real measurement of zero.
 *
 *   Needs root: MMIO via sysfs resourceN, /proc/self/pagemap, mlock,
 *   /dev/cpu/N/msr.
 *
 *   Usage:
 *     sudo bin/bw_run [--bdf BDF] --actor device|host --dir rd|wr
 *          [--hint nc|shared|owned|nc_push] [--target dram:0|dram:1|hdm]
 *          [--ws-bytes N] [--window-bytes N] [--hp 4K|2M|1G]
 *          [--loops N] [--max-times N] [--ports 1|2]
 *          [--setup none|cold|dcoh_warm[:hint]|host_dirty:C|host_shared:C
 *                  |host_llc:C|host_dirty_evict:C|host_dirty_shard:k:c0,..
 *                  |host_shared_multi:c0,..]
 *          [--repeat-with-setup R]
 *          [--chain safe|queued] [--serialize]
 *          [--trace-window N] [--axi-sample] [--pmon-group -1|0..6] [--imc]
 *          [--imc-queue] [--core-pmon] [--core-set pend|offcore|walk|clears|levels]
 *          [--rate-mops R]
 *          [--threads N] [--duration-ms N] [--nt] [--op-socket 0|1]
 *          [--cpus a,b,c] [--case NAME] [--csv PATH] [--notes STR]
 *          [--tag STR] [--dry-run]
 *          [--allow-device-hdm] [--device-bias]
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "avmm.h"
#include "cha_mon.h"
#include "hdm_discover.h"
#include "traffic_generator.h"
#include "util.h"
#include "freqpin.h"

#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_coldwin.h"
#include "bandwidth/bw_hint.h"
#include "bandwidth/bw_host.h"
#include "bandwidth/bw_pmon.h"
#include "bandwidth/bw_tgen.h"

#define BW_MAX_THREADS     128
#define BW_LINE            64u
#define BW_GIB             (1024.0 * 1024.0 * 1024.0)

/* PMON sampler period — deliberately longer than any window this binary runs,
 * so the background sampler NEVER ticks inside a measurement. bw_run takes its
 * own synchronous end-of-window read with cha_mon_read_now() instead.
 *
 * Two things this buys, neither of them speculative:
 *   1. EXACT window edges. The old path slept BW_PMON_INTERVAL_MS + 10 and then
 *      read the sampler's last published sample, so each window was truncated
 *      by up to one interval and padded by a settle in which only ambient
 *      traffic ran. The synchronous read ends the window where the stream ends.
 *   2. No sampler traffic inside the window. At 10 ms the sampler issued ~27 k
 *      MSR-read syscalls/s, each serviced by a cross-CPU call on the target
 *      socket — a real, if small, in-window perturbation by the instrument.
 *
 * WHAT WAS NOT SHOWN, so that nobody later cites this as more than it is: the
 * sampler was SUSPECTED of evicting a CLDEMOTE-placed clean-LLC set out of the
 * shared L3, and a controlled test refuted that (host_llc:36, 8 MiB, nc,
 * 1500 loops, n=3 per arm: no-pmon 0.40/0.36/0.26 DRAM CAS/op, flow group
 * 0.35/0.29/0.56, src_clean group 0.52/0.39/0.35 — one distribution). The
 * clean-LLC set does decay, but from ambient socket-1 L3 pressure, not from
 * the instrument. This change is hygiene and window accuracy. */
#define BW_PMON_INTERVAL_MS 10000
#define BW_PMON_CORE_S0     0
#define BW_PMON_CORE_S1     32

/* AXI valid/ready sampling period. Slow enough not to starve the BAR, fast
 * enough that a multi-second stream yields tens of thousands of samples. */
#define BW_AXI_PERIOD_US    50u

/* Shortest work window worth subtracting an ambient iMC baseline from. Below
 * this the per-channel counter reads themselves are a comparable fraction of
 * the window, so the "net" would be dominated by its own measurement cost. */
#define BW_IMC_IDLE_MIN_S   0.05

/* Global PMON freeze (see include/pmon_msr.h). cha_mon_stop leaves this SET,
 * which silently zeroes every later perf-uncore read on the machine. */
#define BW_MSR_PMON_GBL_FRZ 0x2ff0

#define BW_EXIT_OK    0
#define BW_EXIT_HW    1
#define BW_EXIT_USAGE 2

typedef enum { ACT_DEVICE = 0, ACT_HOST = 1 } actor_e;
typedef enum { DIR_RD = 0, DIR_WR = 1 } dir_e;

typedef struct {
    const char *bdf;
    actor_e     actor;
    dir_e       dir;
    const char *hint_name;
    uint8_t     hint4;

    const char *target;        /* verbatim --target for diagnostics      */
    int         target_node;
    int         is_hdm;

    uint64_t    ws_bytes;
    uint64_t    window_bytes;  /* device: walked window; 0 = whole buffer */
    size_t      hp_bytes;

    int         loops;         /* device: passes over the buffer         */
    uint32_t    max_times;     /* device: per-task TIMES cap             */
    double      rate_mops;     /* device: AGGREGATE offered-load cap in
                                * Mops/s across all ports; 0 = unpaced.
                                * bw_tgen splits it per engine.        */
    int         ports;         /* device: AXI request ports, 1 or 2      */
    /* --p0-dir: port 0 runs its OWN direction, and each task is then split
     * into two CONTIGUOUS halves instead of even/odd. -1 = not given, so
     * port 0 inherits --dir and the split stays even/odd — every historical
     * row. This is the mix_nc row of the device_bw_ceiling design spec: one
     * engine reads the lower half of the window while the other writes the
     * upper half, so the two directions never meet on a line. */
    int         p0_dir;        /* -1 = inherit, else DIR_RD / DIR_WR      */
    uint8_t     p0_hint4;      /* derived from --hint under --p0-dir      */
    uint64_t    wstrb;        /* --wstrb: 0 = full line (ds 2026-09-10)   */
    uint64_t    p0_wstrb;     /* --p0-wstrb; only read under --p0-dir     */
    bw_chain_t  chain;
    int         serialize;
    uint32_t    max_outstanding;

    const char *setup;
    uint64_t    src_cap;       /* holder placement cap: 0 = the structure's
                                * own capacity, BW_CAP_OFF = place it all   */
    int         repeat_setup;  /* G3: R x (re-establish, one-pass measure) */
    int         repeat_invalidate; /* explicit host I-state rebuild each round */
    int         repeat_warmup_ms; /* discarded (re-establish, pass) loop run
                                   * BEFORE the measured reps.  A cold package
                                   * serves the first ~2.5 s of holder snoop
                                   * responses at a lower clock, so a short
                                   * repeat cell measures the ramp, not the
                                   * corner (measured: 343 vs 376 Mops/s on
                                   * SRC.s1_l2.RD_NC.r@1M).  0 = off.        */

    size_t      trace_window;  /* beats; 0 = off                          */
    int         axi_sample;
    int         pmon_group;
    int         imc;
    int         imc_queue;     /* RPQ/WPQ occupancy+inserts, target socket */
    int         core_pmon;     /* host actor: worker-core pending counters */
    int         core_set;      /* BW_VCORE_SET_* for --core-pmon, or
                                * BW_CORE_SET_PEND for the legacy table.
                                * NOT interchangeable: the legacy table and
                                * BW_VCORE_SET_OFFCORE carry different events
                                * in a different slot order.               */

    int         cold_pass;     /* host: (flush, ONE timed pass) rounds     */
    uint64_t    nt_fence_bytes;/* host NT SFENCE cadence; 0 = 4 KiB         */
    int         nt_payload_bytes; /* 0/64 full line, 32 low half            */
    int         cold_settle_us;/* host: idle gap after the flush barrier    */
    /* ds 2026-09-11-cold-read-window: the WINDOWED cold loop. cold_phase is
     * BW_CW_* or -1 = not given, and only -1 keeps the historical loop and
     * its imc_bracket=wall_incl_flush row. */
    int         cold_phase;    /* --cold-counter-phase                     */
    int         cold_drain_us; /* --cold-read-drain-us                     */
    int         cold_warmup_ms;/* --cold-warmup-ms; -1 = the 3000 default  */
    const char *cold_out;      /* --cold-out DIR: summary.json + raw CSVs  */
    int         cold_switch;   /* --cold-counter-switch: BW_CW_SW_*; 0 is
                                * the MSR 0x2ff0 freeze, the default      */
    int         cold_switch_given;
    /* ds §4 B2: --cold-alt-settle-us / --cold-alt-drain-us. Odd rounds use
     * cold_alt_us on that axis; 0 = not paired, 1 = settle, 2 = drain. */
    int         cold_alt_axis;
    int         cold_alt_us;
    int         share_window;  /* host: every thread walks the WHOLE window
                                * (bw_host_cfg_t.share_window)             */
    int         cond_cpu;      /* host lockstep: conductor core, 0 = auto  */
    int         threads;       /* host actor                              */
    int         duration_ms;
    int         use_nt;
    int         op_socket;
    int         cpus[BW_MAX_THREADS];
    int         ncpus;         /* >0 only when --cpus was given           */

    const char *case_name;
    const char *csv;
    const char *user_notes;
    const char *tag;
    int         dry_run;

    /* THE HDM GATE. Two independent things must both hold before a device
     * request carries target_hdm=1: this explicit opt-in (so the capability is
     * never reached by accident) AND a proof, from the kernel's own memory-block
     * map, that every chunk of the buffer really is inside the HDM node's
     * physical window. The flag only ENABLES the check; it never supplies the
     * bit. See doc/specs/done/2026-08-08-bw-source-located-curves-plan.md §7. */
    int         allow_device_hdm;
    int         target_hdm;    /* derived, never parsed */

    /* DEVICE BIAS, same two-part shape and deliberately the same PA proof.
     * device_bias is what was TYPED; d2h_bypass is what actually took effect.
     * They are separate fields because only the second one is a fact about the
     * run: the flag can be set on a cell that is then refused, and a CSV read
     * six months from now has to be able to tell those apart. Everything
     * downstream (the dcfg, the notes column, the post-run flush trigger)
     * reads d2h_bypass; nothing reads device_bias except the gates below.
     * See doc/specs/2026-08-13-tgen-devbias-pressure-host-impl-plan.md §5. */
    int         device_bias;
    int         d2h_bypass;    /* derived, never parsed */
} cfg_t;

/* ------------------------------------------------------------------ */
/* argument parsing                                                    */
/* ------------------------------------------------------------------ */

static void usage(const char *a0)
{
    fprintf(stderr,
      "Usage: sudo %s --actor device|host --dir rd|wr\n"
      "         [--bdf BDF]                    (default 0000:bd:00.1)\n"
      "         [--hint nc|shared|owned|nc_push]  device hint (default nc)\n"
      "                                        post-run: an ALLOCATING hint (shared /\n"
      "                                        owned read, owned write) flushes the DCOH\n"
      "                                        host cache; the row records host_flush_post=\n"
      "         [--target dram:0|dram:1|hdm]   (default dram:1; a DEVICE actor may\n"
      "                                        target hdm only with --allow-device-hdm)\n"
      "         [--ws-bytes N]                 K/M/G suffixes ok (default 8M)\n"
      "         [--window-bytes N]             walk only the first N bytes of\n"
      "                                        the allocation (both actors;\n"
      "                                        host needs a 4 KiB multiple).\n"
      "                                        device: revisit only the first N\n"
      "                                        bytes each pass (default: whole\n"
      "                                        buffer). Allocate MiB-scale so the\n"
      "                                        buffer stays PA-contiguous, then\n"
      "                                        set a small window + many --loops\n"
      "                                        for the device-cache-hit case.\n"
      "         [--hp 4K|2M|1G]                (default 2M)\n"
      "         [--loops N]                    device passes (default 4)\n"
      "         [--max-times N]                device task split (default 262144)\n"
      "         [--ports 1|2]                  device AXI request ports (default 1).\n"
      "                                        1 is the historical launch: one port\n"
      "                                        saturates a 1-request-per-PLD-cycle\n"
      "                                        interface at ~398 Mops/s, so EVERY\n"
      "                                        device plateau this project measured\n"
      "                                        before the second port is a GENERATOR\n"
      "                                        ceiling, not a device one. 2 splits\n"
      "                                        each task even/odd across both\n"
      "                                        engines (same lines, same order, same\n"
      "                                        working set) and raises that ceiling\n"
      "                                        to ~800 Mops/s. Read the per-port\n"
      "                                        BSTAT ar_stall in the notes before\n"
      "                                        the rate: nonzero stall on the nc\n"
      "                                        ruler means the HOST uncore was the\n"
      "                                        limiter, not the ports.\n"
      "         [--p0-dir rd|wr]               port 0 runs its OWN direction and\n"
      "                                        each task is split into two\n"
      "                                        CONTIGUOUS halves instead of\n"
      "                                        even/odd: port 1 walks the lower\n"
      "                                        half of the window, port 0 the\n"
      "                                        upper. Needs --ports 2. Both ports\n"
      "                                        take the SAME --hint name, resolved\n"
      "                                        against their own direction. The\n"
      "                                        batch retires only when both engines\n"
      "                                        finish their half, so a port that\n"
      "                                        ends early idles -- read a low\n"
      "                                        per-port rate with its stall_frac\n"
      "                                        before calling it interference.\n"
      "         [--setup S]                    (default cold), one of:\n"
      "             none                       touch nothing, open no BAR\n"
      "             cold | cold_hdm             cold_hdm also purges the HDM$\n"
      "             dcoh_warm[:nc|shared|owned]  warm the DCOH; the optional\n"
      "                                        hint decouples the warm pass\n"
      "                                        from the measured hint (warm\n"
      "                                        with shared, measure with nc)\n"
      "             host_dirty:C               core C owns every line in M\n"
      "             host_shared:C              core C holds every line clean\n"
      "             host_llc:C                 core C loads, then CLDEMOTEs ->\n"
      "                                        clean LLC, no core copy\n"
      "             host_dirty_evict:C         M, then self-evict L2 -> LLC-M\n"
      "             host_dirty_shard:k:c0,...  k cores, DISJOINT 1 KiB blocks\n"
      "                                        (snoop fan-out; NOT more capacity)\n"
      "             host_dirty_split:k:c0,...  k cores, CONTIGUOUS slices ->\n"
      "                                        a k x L2 core-M source\n"
      "             host_llc_split:k:c0,...    k cores place the clean-L3 set\n"
      "             host_shared_multi:c0,...   every core holds EVERY line\n"
      "         [--src-cap-bytes N]            place at most N bytes of the window\n"
      "                                        in the source structure and CLFLUSH\n"
      "                                        the rest (default: the structure's\n"
      "                                        own capacity)\n"
      "         [--src-no-cap]                 place the WHOLE window and let the\n"
      "                                        tail evict the head (pre-2026-08-10\n"
      "                                        behaviour; the surviving fraction\n"
      "                                        is then unknown)\n"
      "         [--repeat-with-setup R]        R x (re-establish, 1-pass measure);\n"
      "         [--repeat-invalidate]         host NT + setup none: CLFLUSH each round\n"
      "                                        the initial-state number for a\n"
      "                                        corner the stream consumes. Both\n"
      "                                        actors; --actor host additionally\n"
      "                                        needs a setup that places through a\n"
      "                                        holder, and refuses --cold-pass and\n"
      "                                        an explicit --duration-ms (rounds,\n"
      "                                        not a wall budget, set the length)\n"
      "         [--repeat-warmup-ms W]         discarded (re-establish, pass) loop\n"
      "                                        for W ms before the measured reps,\n"
      "                                        so they run at the converged\n"
      "                                        core/uncore clocks (needs\n"
      "                                        --repeat-with-setup)\n"
      "         [--chain safe|queued]          (default queued)\n"
      "         [--serialize]                  TGEN_MODE_SERIALIZE: latency, not bandwidth\n"
      "         [--max-outstanding N]          GLOBAL AXI outstanding cap shared by\n"
      "                                        both engines. 0 (default) bypasses the\n"
      "                                        limiter = the historical open loop.\n"
      "                                        N>0 needs a bitstream with the window\n"
      "                                        limiter (TGEN_WINDOW_CAP) and is\n"
      "                                        REFUSED without it -- a dropped cap\n"
      "                                        would file an unbounded stream under\n"
      "                                        the capped cell's name.\n"
      "         [--trace-window N]             TGEN issue/complete beats (0 = off)\n"
      "         [--axi-sample]                 AXI valid/ready duty sampler\n"
      "         [--pmon-group -1|0..128]       CHA WORK-IDLE group (default -1 = off)\n"
      "                                        0=flow 1=occ 2=snoop 3=src (dirty location\n"
      "                                        witness) 4=src_clean (clean-LLC witness)\n"
      "                                        5=torq (IA/device TOR residency pairs)\n"
      "                                        6=torq_remote (RRQ/IPQ/WBQ, home side)\n"
      "                                        7..116: the named groups of bw_pmon.h\n"
      "                                        117..128: the llc_counter_smoke census\n"
      "                                        (ds 2026-09-11). Every slot writes\n"
      "                                        pm_<slot>, _per_op and _idle notes\n"
      "         [--imc]                        iMC CAS counters on the target socket\n"
      "         [--imc-queue]                  iMC RPQ/WPQ occupancy+inserts (target socket)\n"
      "         [--core-pmon]                  host actor: worker-core pending/stall counters\n"
      "         [--rate-mops R]                device: AGGREGATE offered-load cap in\n"
      "                                        Mops/s across all ports (0 = unpaced).\n"
      "                                        The cap is an UPPER BOUND: always read the\n"
      "                                        achieved rate back; achieved << cap is the\n"
      "                                        finding, not an error.\n"
      "         [--core-set NAME]              which event set --core-pmon opens:\n"
      "                                        pend (default) | offcore | walk | clears |\n"
      "                                        levels | xsnp | remote\n"
      "                                        levels = MEM_LOAD_RETIRED L1/L2/L3 hit + L3 miss,\n"
      "                                        the cache-HIT witness a path1 run needs\n"
      "                                        xsnp   = MEM_LOAD_L3_HIT_RETIRED XSNP_FWD /\n"
      "                                        NO_FWD / NONE + L3_MISS: did ANOTHER CORE on\n"
      "                                        this package forward the line, or did the L3\n"
      "                                        just have it\n"
      "                                        remote = MEM_LOAD_L3_MISS_RETIRED REMOTE_HITM /\n"
      "                                        REMOTE_FWD / REMOTE_DRAM + L3_MISS: the\n"
      "                                        cross-socket twin, for a copy held on the\n"
      "                                        OTHER socket (xsnp counts none of those)\n"
      "         [--threads N] [--duration-ms N] [--nt] [--nt-fence-bytes N] [--op-socket 0|1] [--cpus a,b,c]\n"
      "         [--nt-payload-bytes 32|64] (host NT only; line stride remains 64 B)\n"
      "         [--cold-pass]                  host actor: rounds of (CLFLUSHOPT the\n"
      "                                        window, barrier, walk it EXACTLY once),\n"
      "                                        timing only the walk. Every measured\n"
      "                                        byte then comes from memory at ANY\n"
      "                                        working-set size. Without it the loop\n"
      "                                        re-reads its slice for the whole window\n"
      "                                        and a cache-resident set reports CACHE\n"
      "                                        bandwidth (2 MiB / 2 threads: 280 GiB/s,\n"
      "                                        HDM and DRAM indistinguishable).\n"
      "                                        --dir wr: the pass ENDS with CLFLUSHOPT so\n"
      "                                        the RFO fetch AND the write-back are both\n"
      "                                        timed; equiv_gibs still counts bytes\n"
      "                                        STORED, so a cacheable write moves ~2x\n"
      "                                        that across the bus\n"
      "         [--share-window]               host actor: every thread walks the\n"
      "                                        WHOLE window from its own rotation,\n"
      "                                        instead of one slice each. The\n"
      "                                        per-thread footprint is then the\n"
      "                                        window (one LLC copy, one L1/L2 copy\n"
      "                                        per core) -- the only way N cores can\n"
      "                                        show the shared LLC as a level. Do\n"
      "                                        NOT use it past the LLC capacity:\n"
      "                                        threads convoy on each other's fills\n"
      "                                        and the rate inflates. Refused with\n"
      "                                        --cold-pass / --repeat-with-setup.\n"
      "         [--conductor-cpu N]            host --cold-pass/--repeat-with-setup:\n"
      "                                        park the conducting parent thread on\n"
      "                                        cpu N instead of letting it pick. The\n"
      "                                        automatic pick takes the lowest free\n"
      "                                        core of the WORKERS' package, which is\n"
      "                                        another actor's core whenever the\n"
      "                                        socket is full (a holder set, say).\n"
      "                                        A worker cpu is refused.\n"
      "         [--cold-settle-us N]           idle gap between the flush barrier\n"
      "                                        and the timed pass (control: raise it\n"
      "                                        and see if the rate moves; CLFLUSHOPT\n"
      "                                        is posted). Charged to the flush time\n"
      "         [--cold-counter-phase P]       ds 2026-09-11-cold-read-window: the\n"
      "                                        WINDOWED cold loop. Every round is\n"
      "                                        flush | flush_tail | read | read_tail,\n"
      "                                        and the home iMC CAS pair + M2M dir set\n"
      "                                        count ONE of them in EVERY round\n"
      "                                        (P = flush|flush_tail|read|read_tail|\n"
      "                                        cycle), then the same rounds replay\n"
      "                                        IDLE. P = none: the same loop, no\n"
      "                                        counter. Host cold-pass reads of\n"
      "                                        dram:0|1 only, --setup none, explicit\n"
      "                                        --cpus and --conductor-cpu, 2M pages\n"
      "         [--cold-read-drain-us N]       idle gap after the READ barrier\n"
      "         [--cold-warmup-ms N]           discarded rounds first (default 3000)\n"
      "         [--cold-out DIR]               summary.json + rounds.csv + snaps.csv\n"
      "         [--cold-counter-switch S]      how a window opens and closes:\n"
      "                                        freeze (default) = one MSR 0x2ff0\n"
      "                                        write on the home package, every box\n"
      "                                        at once, proven at open; ioctl = perf\n"
      "                                        enable/disable per fd, milliseconds\n"
      "                                        per edge, boxes open one by one\n"
      "         [--cold-alt-settle-us N]       ds §4 B2 paired rounds: every ODD round\n"
      "         [--cold-alt-drain-us N]        uses N on that axis (one axis per\n"
      "                                        process), even rounds keep the\n"
      "                                        --cold-settle-us / --cold-read-drain-us\n"
      "                                        value; the counters split by the same\n"
      "                                        parity into work/idle and work_alt/idle_alt\n"
      "         [--case NAME] [--csv PATH] [--notes STR] [--tag STR] [--dry-run]\n"
      "         [--allow-device-hdm]           gate for --actor device --target hdm;\n"
      "                                        the bit itself is still derived from the\n"
      "                                        buffer's verified physical location\n"
      "         [--device-bias]                TGEN_CACHE_HINT[7] -> a{r,w}user[4]: the\n"
      "                                        device resolves coherence locally instead\n"
      "                                        of asking the host. Needs --actor device\n"
      "                                        --target hdm --allow-device-hdm, and the\n"
      "                                        SAME PA proof as target_hdm. The cell ends\n"
      "                                        with a mandatory DCOH device-cache flush.\n"
      "                                        Proof it engaged is the trace bit\n"
      "                                        (--trace-window), never a latency delta\n"
      "\n"
      "  trace-window / axi-sample / pmon-group are mutually exclusive: the first\n"
      "  two poll the BAR hard enough to perturb the stream and poison a PMON window.\n"
      "  A device actor targeting hdm needs --allow-device-hdm AND a buffer whose\n"
      "  every chunk is verified inside the HDM node's physical window; the\n"
      "  target_hdm bit is derived from that proof, never from a flag. --device-bias\n"
      "  rides that same proof and is refused if it does not pass.\n",
      a0);
}

/* Byte size with an optional K/M/G suffix. Returns -1 on a malformed value. */
static int parse_size(const char *s, uint64_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || end == s) return -1;
    if (*end) {
        char c = (char)(*end | 0x20);
        if (c == 'k')      v <<= 10;
        else if (c == 'm') v <<= 20;
        else if (c == 'g') v <<= 30;
        else return -1;
        if (end[1] && !((end[1] | 0x20) == 'b' && end[2] == 0)) return -1;
    }
    if (v == 0) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_hp(const char *s, size_t *out)
{
    if (!strcmp(s, "4K") || !strcmp(s, "4k")) { *out = BW_HP_4K; return 0; }
    if (!strcmp(s, "2M") || !strcmp(s, "2m")) { *out = BW_HP_2M; return 0; }
    if (!strcmp(s, "1G") || !strcmp(s, "1g")) { *out = BW_HP_1G; return 0; }
    return -1;
}

static const char *hp_str(size_t hp)
{
    if (hp == BW_HP_1G) return "1G";
    if (hp == BW_HP_2M) return "2M";
    return "4K";
}

/* Map the hint NAME onto a{r,w}user[3:0]. Read and write hints share the same
 * 4-bit encoding space but not the same names, so the direction picks the
 * table (see traffic_generator.h). */
static int parse_hint(dir_e dir, const char *n, uint8_t *out)
{
    if (dir == DIR_RD) {
        if (!strcmp(n, "nc"))     { *out = TGEN_HINT_RD_NC;     return 0; }
        if (!strcmp(n, "shared")) { *out = TGEN_HINT_RD_SHARED; return 0; }
        if (!strcmp(n, "owned"))  { *out = TGEN_HINT_RD_OWNED;  return 0; }
        return -1;
    }
    if (!strcmp(n, "nc"))      { *out = TGEN_HINT_WR_NC;      return 0; }
    if (!strcmp(n, "owned"))   { *out = TGEN_HINT_WR_OWNED;   return 0; }
    if (!strcmp(n, "nc_push")) { *out = TGEN_HINT_WR_NC_PUSH; return 0; }
    return -1;
}

/* The setup grammar lives in bw_host.c so the CLI validator and the executor
 * cannot drift apart — a setup this accepts but bw_setup_state rejects would
 * fail only after the buffer was allocated and the BAR opened. */
static int parse_setup(const char *s) { return bw_setup_valid(s); }

static int parse_cpu_list(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    while (*p && n < max) {
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p || v < 0) return -1;
        out[n++] = (int)v;
        p = end;
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return (n > 0 && !*p) ? n : -1;
}

static int parse_args(int argc, char **argv, cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->bdf         = "0000:bd:00.1";
    c->actor       = ACT_DEVICE;
    c->dir         = DIR_RD;
    c->hint_name   = "nc";
    c->target      = "dram:1";
    c->ws_bytes    = 8ULL << 20;
    c->hp_bytes    = BW_HP_2M;
    c->loops       = 4;
    c->max_times   = 262144;
    c->rate_mops   = 0.0;      /* unpaced */
    c->ports       = 1;      /* the historical single-port launch          */
    c->p0_dir      = -1;     /* port 0 inherits --dir; even/odd split      */
    c->chain       = BW_CHAIN_QUEUED;
    c->setup       = "cold";
    c->pmon_group  = BW_PMON_NONE;
    c->cold_phase     = -1;
    c->cold_warmup_ms = -1;
    c->imc_queue   = 0;
    c->core_pmon   = 0;
    c->core_set    = BW_CORE_SET_PEND;
    c->threads     = 1;
    c->duration_ms = 2000;
    c->op_socket   = 1;      /* LS by default: matches the default dram:1   */

    int have_actor = 0, have_dir = 0, have_duration = 0;
    const char *cpu_list = NULL;

    for (int i = 1; i < argc; i++) {
        const char *k = argv[i];
        #define NEXT() (i + 1 < argc ? argv[++i] : NULL)
        if (!strcmp(k, "--bdf"))            { const char *v = NEXT(); if (!v) return -1; c->bdf = v; }
        else if (!strcmp(k, "--actor"))     { const char *v = NEXT(); if (!v) return -1;
            if (!strcmp(v, "device")) c->actor = ACT_DEVICE;
            else if (!strcmp(v, "host")) c->actor = ACT_HOST;
            else { fprintf(stderr, "bad --actor %s (device|host)\n", v); return -1; }
            have_actor = 1; }
        else if (!strcmp(k, "--dir"))       { const char *v = NEXT(); if (!v) return -1;
            if (!strcmp(v, "rd")) c->dir = DIR_RD;
            else if (!strcmp(v, "wr")) c->dir = DIR_WR;
            else { fprintf(stderr, "bad --dir %s (rd|wr)\n", v); return -1; }
            have_dir = 1; }
        else if (!strcmp(k, "--hint"))      { const char *v = NEXT(); if (!v) return -1; c->hint_name = v; }
        else if (!strcmp(k, "--target"))    { const char *v = NEXT(); if (!v) return -1; c->target = v; }
        else if (!strcmp(k, "--ws-bytes"))  { const char *v = NEXT(); if (!v) return -1;
            if (parse_size(v, &c->ws_bytes)) { fprintf(stderr, "bad --ws-bytes %s\n", v); return -1; } }
        else if (!strcmp(k, "--window-bytes")) { const char *v = NEXT(); if (!v) return -1;
            if (parse_size(v, &c->window_bytes)) { fprintf(stderr, "bad --window-bytes %s\n", v); return -1; } }
        else if (!strcmp(k, "--hp"))        { const char *v = NEXT(); if (!v) return -1;
            if (parse_hp(v, &c->hp_bytes)) { fprintf(stderr, "bad --hp %s (4K|2M|1G)\n", v); return -1; } }
        else if (!strcmp(k, "--loops"))     { const char *v = NEXT(); if (!v) return -1; c->loops = atoi(v); }
        else if (!strcmp(k, "--rate-mops")) { const char *v = NEXT(); if (!v) return -1;
            c->rate_mops = atof(v); }
        else if (!strcmp(k, "--ports"))     { const char *v = NEXT(); if (!v) return -1;
            c->ports = atoi(v); }
        else if (!strcmp(k, "--p0-dir"))    { const char *v = NEXT(); if (!v) return -1;
            if (!strcmp(v, "rd")) c->p0_dir = DIR_RD;
            else if (!strcmp(v, "wr")) c->p0_dir = DIR_WR;
            else { fprintf(stderr, "bad --p0-dir %s (rd|wr)\n", v); return -1; } }
        else if (!strcmp(k, "--max-times")) { const char *v = NEXT(); if (!v) return -1;
            c->max_times = (uint32_t)strtoul(v, NULL, 0); }
        else if (!strcmp(k, "--setup"))     { const char *v = NEXT(); if (!v) return -1; c->setup = v; }
        else if (!strcmp(k, "--src-cap-bytes")) { const char *v = NEXT(); if (!v) return -1;
            if (parse_size(v, &c->src_cap) || c->src_cap == 0) {
                fprintf(stderr, "bad --src-cap-bytes %s\n", v); return -1; } }
        else if (!strcmp(k, "--src-no-cap")) { c->src_cap = BW_CAP_OFF; }
        else if (!strcmp(k, "--repeat-invalidate")) { c->repeat_invalidate = 1; }
        else if (!strcmp(k, "--repeat-with-setup")) { const char *v = NEXT(); if (!v) return -1;
            c->repeat_setup = atoi(v); }
        else if (!strcmp(k, "--repeat-warmup-ms")) { const char *v = NEXT(); if (!v) return -1;
            c->repeat_warmup_ms = atoi(v); }
        else if (!strcmp(k, "--chain"))     { const char *v = NEXT(); if (!v) return -1;
            if (!strcmp(v, "safe")) c->chain = BW_CHAIN_SAFE;
            else if (!strcmp(v, "queued")) c->chain = BW_CHAIN_QUEUED;
            else { fprintf(stderr, "bad --chain %s (safe|queued)\n", v); return -1; } }
        else if (!strcmp(k, "--serialize"))     { c->serialize = 1; }
        else if (!strcmp(k, "--max-outstanding")) { const char *v = NEXT(); if (!v) return -1;
            c->max_outstanding = (uint32_t)strtoul(v, NULL, 0); }
        else if (!strcmp(k, "--trace-window"))  { const char *v = NEXT(); if (!v) return -1;
            c->trace_window = (size_t)strtoull(v, NULL, 0); }
        else if (!strcmp(k, "--axi-sample"))    { c->axi_sample = 1; }
        else if (!strcmp(k, "--pmon-group"))    { const char *v = NEXT(); if (!v) return -1;
            c->pmon_group = atoi(v); }
        else if (!strcmp(k, "--imc"))           { c->imc = 1; }
        else if (!strcmp(k, "--imc-queue"))     { c->imc_queue = 1; }
        else if (!strcmp(k, "--core-pmon"))     { c->core_pmon = 1; }
        else if (!strcmp(k, "--core-set"))      { const char *v = NEXT(); if (!v) return -1;
            if      (!strcmp(v, "pend"))    c->core_set = BW_CORE_SET_PEND;
            else if (!strcmp(v, "offcore")) c->core_set = BW_VCORE_SET_OFFCORE;
            else if (!strcmp(v, "walk"))    c->core_set = BW_VCORE_SET_WALK;
            else if (!strcmp(v, "clears"))  c->core_set = BW_VCORE_SET_CLEARS;
            else if (!strcmp(v, "levels"))  c->core_set = BW_VCORE_SET_LEVELS;
            /* XSNP is the ONLY witness that separates "another core forwarded
             * it" from "the L3 had it". MEM_LOAD_RETIRED cannot: a cross-core
             * snoop transfer is counted under neither L3_HIT nor L3_MISS, so
             * under `levels` it shows up only as an unexplained shortfall.
             * REMOTE is its cross-socket twin -- 0xd2 counts only loads that
             * stayed on package, so a copy held by the OTHER socket's core
             * retires as an L3 MISS and lands in none of the XSNP slots. Pick
             * by where the holder is, not by what you expect to find. */
            else if (!strcmp(v, "xsnp"))    c->core_set = BW_VCORE_SET_XSNP;
            else if (!strcmp(v, "remote"))  c->core_set = BW_VCORE_SET_REMOTE;
            else { fprintf(stderr, "bad --core-set %s "
                           "(pend|offcore|walk|clears|levels|xsnp|remote)\n", v);
                   return -1; } }
        else if (!strcmp(k, "--threads"))       { const char *v = NEXT(); if (!v) return -1; c->threads = atoi(v); }
        else if (!strcmp(k, "--duration-ms"))   { const char *v = NEXT(); if (!v) return -1;
            c->duration_ms = atoi(v); have_duration = 1; }
        else if (!strcmp(k, "--nt"))            { c->use_nt = 1; }
        else if (!strcmp(k, "--nt-payload-bytes")) { const char *v = NEXT(); if (!v) return -1;
            if (strcmp(v, "32") && strcmp(v, "64")) {
                fprintf(stderr, "--nt-payload-bytes must be 32 or 64\n"); return -1; }
            c->nt_payload_bytes = !strcmp(v, "32") ? 32 : 64; }
        else if (!strcmp(k, "--nt-fence-bytes")) { const char *v = NEXT(); if (!v) return -1;
            if (parse_size(v, &c->nt_fence_bytes)) {
                fprintf(stderr, "bad --nt-fence-bytes %s\n", v); return -1; } }
        else if (!strcmp(k, "--cold-pass"))     { c->cold_pass = 1; }
        else if (!strcmp(k, "--share-window"))  { c->share_window = 1; }
        else if (!strcmp(k, "--cold-settle-us")) { const char *v = NEXT(); if (!v) return -1;
            c->cold_settle_us = atoi(v); }
        else if (!strcmp(k, "--cold-counter-phase")) { const char *v = NEXT(); if (!v) return -1;
            c->cold_phase = bw_cw_phase_parse(v);
            if (c->cold_phase < 0) {
                fprintf(stderr, "bad --cold-counter-phase %s "
                        "(read|flush|flush_tail|read_tail|cycle|none)\n", v);
                return -1; } }
        else if (!strcmp(k, "--cold-read-drain-us") || !strcmp(k, "--cold-warmup-ms")) {
            const char *v = NEXT(); if (!v) return -1;
            char *e = NULL;
            long x = strtol(v, &e, 10);
            if (!*v || *e || x < 0 || x > 100000000L) {
                fprintf(stderr, "bad %s %s (an integer >= 0)\n", k, v); return -1; }
            if (!strcmp(k, "--cold-read-drain-us")) c->cold_drain_us = (int)x;
            else                                    c->cold_warmup_ms = (int)x; }
        else if (!strcmp(k, "--cold-out"))      { const char *v = NEXT(); if (!v) return -1; c->cold_out = v; }
        else if (!strcmp(k, "--cold-counter-switch")) { const char *v = NEXT(); if (!v) return -1;
            c->cold_switch = bw_cw_switch_parse(v);
            if (c->cold_switch < 0) {
                fprintf(stderr, "bad --cold-counter-switch %s (freeze|ioctl)\n", v);
                return -1; }
            c->cold_switch_given = 1; }
        else if (!strcmp(k, "--cold-alt-settle-us") || !strcmp(k, "--cold-alt-drain-us")) {
            const char *v = NEXT(); if (!v) return -1;
            char *e = NULL;
            long x = strtol(v, &e, 10);
            if (!*v || *e || x < 0 || x > 100000000L) {
                fprintf(stderr, "bad %s %s (an integer >= 0)\n", k, v); return -1; }
            const int axis = !strcmp(k, "--cold-alt-settle-us") ? 1 : 2;
            if (c->cold_alt_axis && c->cold_alt_axis != axis) {
                fprintf(stderr, "REFUSED: --cold-alt-settle-us with --cold-alt-drain-us; "
                                "a B2 process alternates ONE boundary\n");
                return -1; }
            c->cold_alt_axis = axis;
            c->cold_alt_us   = (int)x; }
        else if (!strcmp(k, "--conductor-cpu")) { const char *v = NEXT(); if (!v) return -1;
            c->cond_cpu = atoi(v); }
        else if (!strcmp(k, "--op-socket"))     { const char *v = NEXT(); if (!v) return -1; c->op_socket = atoi(v); }
        else if (!strcmp(k, "--cpus"))          { const char *v = NEXT(); if (!v) return -1; cpu_list = v; }
        else if (!strcmp(k, "--case"))          { const char *v = NEXT(); if (!v) return -1; c->case_name = v; }
        else if (!strcmp(k, "--csv"))           { const char *v = NEXT(); if (!v) return -1; c->csv = v; }
        else if (!strcmp(k, "--notes"))         { const char *v = NEXT(); if (!v) return -1; c->user_notes = v; }
        else if (!strcmp(k, "--tag"))           { const char *v = NEXT(); if (!v) return -1; c->tag = v; }
        else if (!strcmp(k, "--dry-run"))       { c->dry_run = 1; }
        else if (!strcmp(k, "--allow-device-hdm")) { c->allow_device_hdm = 1; }
        else if (!strcmp(k, "--device-bias"))      { c->device_bias = 1; }
        /* The strobe changes the D2H OPCODE, not the payload size: `nc`
         * becomes WOWrInv and `nc_push` becomes WrInv. Named masks only here —
         * mask_id is a frozen CSV field and a raw hex would not have one — plus
         * a 0x escape for the offset sweeps the design spec leaves open. */
        else if (!strcmp(k, "--wstrb") || !strcmp(k, "--p0-wstrb")) {
            const char *v = NEXT(); if (!v) return -1;
            uint64_t w = tgen_wstrb_from_name(v);
            if (!w && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
                char *end = NULL; w = strtoull(v + 2, &end, 16);
                if (!end || *end) w = 0;
            }
            if (!w) {
                fprintf(stderr, "bad %s %s (want full64|lo8|lo32|lo63|hi8|"
                        "alternating32|0xHEX; an empty strobe is refused by "
                        "the RTL)\n", k, v);
                return -1;
            }
            if (!strcmp(k, "--wstrb")) c->wstrb = w; else c->p0_wstrb = w;
        }
        else { fprintf(stderr, "unknown arg %s\n", k); return -1; }
        #undef NEXT
    }

    if (!have_actor || !have_dir) {
        fprintf(stderr, "--actor and --dir are required\n");
        return -1;
    }
    if (parse_hint(c->dir, c->hint_name, &c->hint4) != 0) {
        fprintf(stderr, "bad --hint %s for --dir %s (rd: nc|shared|owned, "
                        "wr: nc|owned|nc_push)\n",
                c->hint_name, c->dir == DIR_RD ? "rd" : "wr");
        return -1;
    }
    /* Port 0's hint comes from the SAME --hint name, re-resolved against port
     * 0's direction: `--hint nc --dir rd --p0-dir wr` is RdCurr on port 1 and
     * WOWrInvF on port 0, which is what the mix_nc row means. One name, two
     * opcodes — the alternative (a second --p0-hint flag) would let the two
     * halves express different coherence intents, and then the row is two
     * experiments, not one. Not every name is legal in both directions
     * (`shared` is read-only, `nc_push` write-only), so this can fail. */
    if (c->p0_dir >= 0 &&
        parse_hint(c->p0_dir, c->hint_name, &c->p0_hint4) != 0) {
        fprintf(stderr, "REFUSED: --hint %s has no meaning for --p0-dir %s "
                        "(rd: nc|shared|owned, wr: nc|owned|nc_push). Both "
                        "ports of a mixed row take the same hint NAME.\n",
                c->hint_name, c->p0_dir == DIR_RD ? "rd" : "wr");
        return -1;
    }
    if (parse_setup(c->setup) != 0) {
        fprintf(stderr, "bad --setup %s\n"
                "  (none|cold|cold_hdm|dcoh_warm[:nc|shared|owned]\n"
                "   |host_dirty:C|host_shared:C|host_llc:C\n"
                "   |host_dirty_evict:C|host_dirty_shard:k:c0,c1,...\n"
                "   |host_shared_multi:c0,c1,...)\n", c->setup);
        return -1;
    }
    if (c->repeat_invalidate && (c->actor != ACT_HOST || c->repeat_setup <= 0 ||
                                strcmp(c->setup, "none") || !c->use_nt || c->dir != DIR_WR)) {
        fprintf(stderr, "REFUSED: --repeat-invalidate requires host NT write, setup none, repeat-with-setup\n");
        return -1;
    }
    if (c->repeat_setup < 0) {
        fprintf(stderr, "--repeat-with-setup must be >= 1\n"); return -1; }
    if (c->repeat_warmup_ms < 0) {
        fprintf(stderr, "--repeat-warmup-ms must be >= 0\n"); return -1; }
    if (c->repeat_warmup_ms > 0 && c->repeat_setup <= 0) {
        fprintf(stderr, "--repeat-warmup-ms needs --repeat-with-setup\n");
        return -1; }
    if (c->repeat_setup > 0) {
        if (c->actor == ACT_HOST) {
            /* The host twin of the device mode: R x (rebuild the holder's
             * state, read it EXACTLY once). It only means anything when there
             * IS a holder to rebuild -- a cold or dcoh_warm setup places
             * nothing through one, so the rebuild would be a no-op and every
             * pass after the first would read whatever the previous pass left
             * behind, under the first pass's name. */
            uint64_t placed = 0;
            int      nhold  = 0;
            uint64_t win = c->window_bytes ? c->window_bytes : c->ws_bytes;
            if (bw_setup_placed_preview(c->setup, win, c->src_cap,
                                        &placed, &nhold) != 0) {
                /* Path2's full-line NT store does not allocate a cache copy,
                 * so a fresh invalid line remains an I control on every
                 * round.  It needs the same lockstep round boundaries as the
                 * holder arm, but deliberately has no holder to rebuild. */
                if (!strcmp(c->setup, "none") && c->use_nt) {
                    placed = 0;
                    nhold = 0;
                } else {
                fprintf(stderr,
                    "REFUSED: --repeat-with-setup --actor host needs a setup that\n"
                    "  places through a HOLDER (host_dirty*, host_shared*, host_llc*).\n"
                    "  --setup %s places nothing to re-establish, so every round\n"
                    "  after the first would measure the state the previous round\n"
                    "  left behind.\n", c->setup);
                return -1;
                }
            }
            if (c->cold_pass) {
                fprintf(stderr,
                    "REFUSED: --repeat-with-setup with --cold-pass. They are the two\n"
                    "  halves of one choice: cold-pass flushes so the source is MEMORY,\n"
                    "  repeat-with-setup rebuilds a holder so the source is ANOTHER\n"
                    "  CORE. Pick one.\n");
                return -1;
            }
            if (have_duration) {
                fprintf(stderr,
                    "REFUSED: --repeat-with-setup with --duration-ms. Under repeat the\n"
                    "  length is R rounds, not a wall budget -- the corner is consumed\n"
                    "  by the pass that measures it, so a duration would silently vary\n"
                    "  how many initial-state passes the row contains.\n");
                return -1;
            }
        } else if (c->actor != ACT_DEVICE) {
            fprintf(stderr, "--repeat-with-setup applies to --actor device|host\n");
            return -1;
        }
        /* The re-establish traffic is host coherence work on the very lines
         * under test, and it would land inside the PMON WORK window as if it
         * were the measured stream. There is no honest subtraction for that,
         * so the combination is refused rather than silently reported. */
        if (c->pmon_group != BW_PMON_NONE) {
            fprintf(stderr,
                "REFUSED: --repeat-with-setup with --pmon-group. Re-establishing\n"
                "  the state is itself host coherence traffic on the measured\n"
                "  lines, and it would be counted as if it were the stream.\n"
                "  Take the PMON evidence from the steady-state cell instead.\n");
            return -1;
        }
        if (c->imc_queue) {
            /* The iMC CAS path brackets each pass separately under repeat; the
             * queue counters have no such per-pass path (yet). */
            fprintf(stderr,
                "REFUSED: --repeat-with-setup with --imc-queue\n");
            return -1;
        }
        if (c->trace_window > 0 || c->axi_sample) {
            fprintf(stderr, "REFUSED: --repeat-with-setup with a BAR instrument "
                            "(--trace-window/--axi-sample)\n");
            return -1;
        }
    }
    if (c->cond_cpu != 0) {
        /* Only the two lockstep host modes have a conducting parent at all;
         * anywhere else the flag would be accepted and do nothing. */
        if (c->cond_cpu < 0) {
            fprintf(stderr, "--conductor-cpu must be >= 0 (0 = auto)\n");
            return -1;
        }
        if (c->actor != ACT_HOST || !(c->cold_pass || c->repeat_setup > 0)) {
            fprintf(stderr, "REFUSED: --conductor-cpu needs --actor host with "
                            "--cold-pass or --repeat-with-setup (only those "
                            "have a conducting parent thread)\n");
            return -1;
        }
    }
    if (c->share_window) {
        if (c->actor != ACT_HOST) {
            fprintf(stderr, "REFUSED: --share-window is host-actor only (a device "
                            "actor has no thread slices to share)\n");
            return -1;
        }
        if (c->cold_pass || c->repeat_setup > 0) {
            fprintf(stderr,
                "REFUSED: --share-window with --cold-pass / --repeat-with-setup.\n"
                "  Those flush or rebuild PER SLICE, and under --share-window every\n"
                "  worker's slice is the same lines -- each round would flush the\n"
                "  copies the other workers are being timed on.\n");
            return -1;
        }
    }
    if (c->ws_bytes < BW_LINE) { fprintf(stderr, "--ws-bytes must be >= 64\n"); return -1; }
    if (c->window_bytes) {
        if (c->window_bytes % BW_LINE) {
            fprintf(stderr, "--window-bytes must be a multiple of 64\n"); return -1; }
        if (c->actor != ACT_DEVICE && (c->window_bytes % 4096)) {
            /* the host walker streams and counts whole 4 KiB blocks */
            fprintf(stderr, "--window-bytes must be a multiple of 4096 for "
                            "--actor host\n"); return -1; }
        if (c->window_bytes > c->ws_bytes) {
            fprintf(stderr, "--window-bytes %" PRIu64 " exceeds --ws-bytes %" PRIu64 "\n",
                    c->window_bytes, c->ws_bytes); return -1; }
    }
    if (c->loops < 1)          { fprintf(stderr, "--loops must be >= 1\n");    return -1; }
    if (c->pmon_group < BW_PMON_NONE || c->pmon_group >= BW_PMON_NGROUPS) {
        fprintf(stderr, "bad --pmon-group %d (-1..%d)\n", c->pmon_group, BW_PMON_NGROUPS - 1);
        return -1;
    }
    if (c->core_pmon && c->actor != ACT_HOST) {
        /* The core counters bracket the HOST WORKER cores; a device actor has
         * no worker-core list and would silently sample the wrong CPUs. */
        fprintf(stderr, "REFUSED: --core-pmon is host-actor only\n");
        return -1;
    }
    if (c->core_set != BW_CORE_SET_PEND && !c->core_pmon) {
        fprintf(stderr, "REFUSED: --core-set needs --core-pmon\n");
        return -1;
    }
    if (c->op_socket != 0 && c->op_socket != 1) {
        fprintf(stderr, "bad --op-socket %d (0|1)\n", c->op_socket);
        return -1;
    }

    /* Target resolution. "hdm" needs the CPU-less CXL node, which only the
     * kernel knows; dram:N is the NUMA node verbatim. */
    if (!strcmp(c->target, "hdm")) {
        c->is_hdm = 1;
        c->target_node = -1;   /* filled by hdm_discover() later */
    } else if (!strncmp(c->target, "dram:", 5)) {
        char *end = NULL;
        long n = strtol(c->target + 5, &end, 10);
        if (*end || n < 0) { fprintf(stderr, "bad --target %s\n", c->target); return -1; }
        c->target_node = (int)n;
    } else {
        fprintf(stderr, "bad --target %s (dram:0|dram:1|hdm)\n", c->target);
        return -1;
    }

    /* THE wedge-avoidance gate. An HDM PA needs a{r,w}user[5] (target_hdm) set,
     * and misdriving that bit wedges the DCOH MSHR until the machine is
     * power-cycled — not even a CXL reset recovers it.
     *
     * The bit itself is deterministic (1 iff the PA is inside the HDM range),
     * so this is an invariant-checking problem rather than a gamble; the proof
     * is done after allocation, against the kernel's memory-block map. What
     * this flag buys is that the capability cannot be reached by accident: a
     * plain `--target hdm` on a device actor still refuses. */
    if (c->actor == ACT_DEVICE && c->is_hdm && !c->allow_device_hdm) {
        fprintf(stderr,
            "REFUSED: --actor device --target hdm without --allow-device-hdm.\n"
            "  An HDM PA needs a{r,w}user[5] (target_hdm) set, and misdriving that\n"
            "  bit wedges the DCOH MSHR — only a power cycle recovers it, not even\n"
            "  a CXL reset. Pass --allow-device-hdm to enable the guarded path;\n"
            "  every chunk's PA is then verified inside the HDM node's window\n"
            "  before a single register is written, and the run is refused if any\n"
            "  chunk is outside or the window cannot be read.\n"
            "  Do this only with an operator present (power-cycle contingency).\n");
        return -1;
    }
    if (c->allow_device_hdm && !(c->actor == ACT_DEVICE && c->is_hdm))
        fprintf(stderr, "[warn] --allow-device-hdm has no effect without "
                        "--actor device --target hdm\n");

    /* DEVICE BIAS — the PRE-conditions only. The real gate cannot live here:
     * bit 7 is legal only on a PA inside the device's HDM window, and this
     * function runs before the buffer exists, so it has no PA to judge. What
     * it can do is refuse every combination that is wrong regardless of the
     * PA, before a single register is touched. The post-proof half sits next
     * to the target_hdm derivation in main().
     *
     * All three are HARD errors rather than warnings, because a --device-bias
     * that quietly does nothing is the failure mode the whole plan is written
     * against: the mode is invisible in the rate (the only honest proof it
     * engaged is the trace beat), so a silent no-op would publish a Host-Bias
     * number under a Device-Bias name. */
    if (c->device_bias) {
        if (c->actor != ACT_DEVICE) {
            fprintf(stderr,
                "REFUSED: --device-bias with --actor host. Bit 7 is an AXI user\n"
                "  bit on the device's own request; a host core cannot set it.\n");
            return -1;
        }
        if (!c->is_hdm) {
            fprintf(stderr,
                "REFUSED: --device-bias with --target %s. a{r,w}user[4] has a\n"
                "  meaning only for a PA inside the device's HDM range, and the RTL\n"
                "  does NOT check that — so on host-attached memory this would not\n"
                "  fail, it would produce a row whose name is a lie. Use\n"
                "  --target hdm --allow-device-hdm.\n", c->target);
            return -1;
        }
        if (!c->allow_device_hdm) {
            /* Unreachable while the gate above stands, and kept anyway: it is
             * the one that names --device-bias in the message, and it must not
             * depend on the ordering of two independent checks. */
            fprintf(stderr,
                "REFUSED: --device-bias needs --allow-device-hdm — it rides the\n"
                "  same physical-address proof as target_hdm.\n");
            return -1;
        }
    }

    /* A LATENT WEDGE, found while threading device bias and closed here rather
     * than left armed. bw_setup_state()'s `dcoh_warm` branch builds its own
     * bw_dev_cfg_t and streams REAL ADDRESSES from the buffer, but it has no
     * target_hdm field to set — bw_setup_state is not told where the buffer is,
     * so the warm pass would issue a{r,w}user[5]=0 against HDM PAs. That
     * wedges the DCOH MSHR, and only a power cycle recovers
     * it. Every other setup is safe by construction — `cold`/`cold_hdm` use the
     * address-free EXT_FLUSH ops plus host CLFLUSH, and the holder setups are
     * host-side only.
     *
     * Refusing is the honest fix at this layer; the real one is to thread the
     * proven target_hdm into bw_setup_state(), which is a signature change
     * across include/bandwidth/bw_host.h and its three call sites. Until then
     * this combination is unreachable rather than dangerous.
     *
     * The ACTOR is deliberately not part of the condition. `dcoh_warm` is one
     * of the three setups that open the BAR for a HOST actor too, and the warm
     * pass it runs is the same device stream over the same PAs — so
     * `--actor host --target hdm --setup dcoh_warm` is exactly as dangerous as
     * the device-actor spelling, and nothing about the host side makes it
     * safer. */
    if (c->is_hdm && !strncmp(c->setup, "dcoh_warm", 9)) {
        fprintf(stderr,
            "REFUSED: --target hdm --setup %s.\n"
            "  The warm pass streams buffer addresses through bw_setup_state(),\n"
            "  which cannot set target_hdm — it would drive a{r,w}user[5]=0 at an\n"
            "  HDM PA and wedge the DCOH MSHR until a power cycle. This holds for\n"
            "  --actor host too: dcoh_warm opens the BAR and issues device reads\n"
            "  whichever actor is measured.\n"
            "  Use --setup cold_hdm (it purges the HDM$ with the address-free\n"
            "  EXT_FLUSH ops) and warm with --loops if the row needs a warm cache.\n",
            c->setup);
        return -1;
    }

    /* Instrument exclusion: the trace drain and the AXI sampler each poll the
     * BAR continuously, so running two of them halves the sampling rate of
     * both and perturbs the stream; either one adds MMIO traffic that lands in
     * a PMON window as if it were the workload. */
    int n_bar_instr = (c->trace_window > 0) + (c->axi_sample != 0);
    if (n_bar_instr > 1) {
        fprintf(stderr, "REFUSED: --trace-window and --axi-sample together — "
                        "both poll the BAR and would starve each other.\n");
        return -1;
    }
    if (c->pmon_group != BW_PMON_NONE && n_bar_instr > 0) {
        fprintf(stderr, "REFUSED: --pmon-group with %s — BAR polling pollutes "
                        "the PMON WORK window.\n",
                c->trace_window > 0 ? "--trace-window" : "--axi-sample");
        return -1;
    }
    if (c->actor == ACT_HOST && n_bar_instr > 0) {
        fprintf(stderr, "REFUSED: %s is a device-actor instrument (the TGEN "
                        "engine reports it); use --actor device.\n",
                c->trace_window > 0 ? "--trace-window" : "--axi-sample");
        return -1;
    }

    /* ---- byte-strobe gates ---------------------------------------------
     * bw_dev_stream refuses these too, but that is after the hardware is open —
     * and a sweeper's --dry-run is the gate that is supposed to catch a
     * malformed command line, so they have to fail here as well. */
    if (c->wstrb && c->dir != DIR_WR) {
        fprintf(stderr, "REFUSED: --wstrb needs --dir wr — a read issues no W "
                        "beat, so the mask cannot reach the wire and the row "
                        "would be a full read wearing a partial-write name.\n");
        return -1;
    }
    if (c->p0_wstrb && c->p0_dir != DIR_WR) {
        fprintf(stderr, "REFUSED: --p0-wstrb needs --p0-dir wr.\n");
        return -1;
    }
    if ((c->wstrb || c->p0_wstrb) && c->actor != ACT_DEVICE) {
        fprintf(stderr, "REFUSED: --wstrb applies to --actor device — it is the "
                        "AXI byte strobe of a device write, not a host store.\n");
        return -1;
    }

    /* ---- --ports gates -------------------------------------------------- */
    if (c->rate_mops < 0.0) {
        fprintf(stderr, "--rate-mops must be >= 0 (0 = unpaced)\n"); return -1; }
    if (c->rate_mops > 0.0 && c->actor != ACT_DEVICE) {
        fprintf(stderr, "REFUSED: --rate-mops is device-actor only "
                        "(the host side paces with --threads)\n"); return -1; }
    if (c->ports != 1 && c->ports != 2) {
        fprintf(stderr, "--ports must be 1 or 2 (got %d)\n", c->ports);
        return -1;
    }
    if (c->ports == 2) {
        if (c->actor == ACT_HOST) {
            fprintf(stderr, "REFUSED: --ports 2 is a property of the DEVICE's "
                            "AXI request path; a host actor has no ports. Use "
                            "--threads for host concurrency.\n");
            return -1;
        }
        /* THE RTL REFUSES THIS, so refusing it here is only about the error
         * message. traffic_generator_axi.sv:255 has
         * `two_port_run && global_running` in start_refused, because the trace
         * ring accepts one beat per cycle and two running engines are two
         * independent beat sources. bw_trace_start() is what raises
         * global_running. Left to the hardware, every task of the stream would
         * come back TGEN_STATUS_REFUSED with no AR issued — which reads like a
         * wedge, not like a usage error. */
        if (c->trace_window > 0) {
            fprintf(stderr, "REFUSED: --ports 2 with --trace-window. The RTL "
                            "refuses a two-port start while the unified trace "
                            "is running (the ring takes one beat per cycle and "
                            "two engines are two sources). Trace on --ports 1, "
                            "or drop the trace.\n");
            return -1;
        }
        /* --axi-sample is not refused by hardware; it is refused because it
         * cannot answer the question the row exists to ask. TGEN_DBG_AXI_CHAN
         * is a live PORT-1 host-poll snapshot whose bits are independently
         * 2FF-synced (fpga_spec §4.8), so it says nothing about port 0 even in
         * principle, and its background BAR polling perturbs the stream it is
         * meant to characterise. The per-port BSTAT counters, which every
         * device row now carries for free, are the replacement. */
        if (c->axi_sample) {
            fprintf(stderr, "REFUSED: --ports 2 with --axi-sample. "
                            "TGEN_DBG_AXI_CHAN is a live PORT-1 snapshot and "
                            "cannot see port 0; the per-port BSTAT "
                            "ar_valid/ar_stall/ar_fire in the notes is the "
                            "instrument for this row.\n");
            return -1;
        }
        if (c->serialize)
            fprintf(stderr, "[warn] --ports 2 with --serialize: each engine is "
                            "held to ONE outstanding request, so this measures "
                            "2 x latency, not the two-port issue rate. The tell "
                            "is bstat_rd_inflight_max <= 8.\n");
        /* --device-bias is refused for a reason that is a real gap and not a
         * safety rule: bw_dev_stream() passes d2h_bypass into the per-leg
         * config, so the mechanism is there — but no Device-Bias row has ever
         * been run on this platform at all, let alone a
         * two-port one, and a first Device-Bias measurement should not also be
         * a first two-port measurement. Bring it up on one port first. */
        if (c->device_bias) {
            fprintf(stderr, "REFUSED: --ports 2 with --device-bias. Device bias "
                            "has never been exercised on hardware on this "
                            "platform; bring it up on --ports 1 before adding "
                            "a second variable.\n");
            return -1;
        }
    }

    /* ---- --p0-dir gates -------------------------------------------------
     *
     * Each refusal below is a case where the flag would still produce a clean
     * SUCCESS and a plausible rate for a measurement nobody asked for.
     *
     *  ports != 2      there is no port 0 to give a direction to, so the row
     *                  would silently be a plain single-direction one.
     *  actor != device a host actor has no AXI ports at all.
     *  repeat-with-setup  the setup re-establishes a line STATE, and half the
     *                  window is then consumed by a write stream the setup
     *                  knows nothing about. The re-establish would be
     *                  measuring its own damage.
     *  serialize       one outstanding request per engine: the two halves stop
     *                  overlapping, which is the whole content of the row.
     *  trace-window    the RTL already refuses a two-port start under the
     *                  unified trace; named here so the message is the usage
     *                  error and not a wedge.
     *  a placing setup the holder places a coherence state over the WHOLE
     *                  window, and port 0's writes destroy it on the upper
     *                  half only — a half-constructed source with no witness
     *                  that says which half a given op hit. */
    if (c->p0_dir >= 0) {
        if (c->actor != ACT_DEVICE) {
            fprintf(stderr, "REFUSED: --p0-dir is device-actor only "
                            "(the AXI request ports are the device's).\n");
            return -1;
        }
        if (c->ports != 2) {
            fprintf(stderr, "REFUSED: --p0-dir needs --ports 2 — port 0's "
                            "direction needs port 0.\n");
            return -1;
        }
        if (c->repeat_setup > 0) {
            fprintf(stderr, "REFUSED: --p0-dir with --repeat-with-setup. The "
                            "re-established state covers the whole window and "
                            "port 0's half overwrites it; the reps would "
                            "measure their own damage.\n");
            return -1;
        }
        if (c->serialize) {
            fprintf(stderr, "REFUSED: --p0-dir with --serialize. One "
                            "outstanding request per engine removes the "
                            "overlap between the two halves, which is the only "
                            "thing this row measures.\n");
            return -1;
        }
        if (c->trace_window > 0) {
            fprintf(stderr, "REFUSED: --p0-dir with --trace-window (the RTL "
                            "refuses any two-port start while the unified "
                            "trace runs).\n");
            return -1;
        }
        if (strcmp(c->setup, "none") && strcmp(c->setup, "cold")) {
            fprintf(stderr, "REFUSED: --p0-dir with --setup %s. A placing "
                            "setup builds a state over the WHOLE window, and "
                            "port 0's writes destroy it on the upper half "
                            "only. Use --setup cold or none.\n", c->setup);
            return -1;
        }
    }

    if (cpu_list) {
        c->ncpus = parse_cpu_list(cpu_list, c->cpus, BW_MAX_THREADS);
        if (c->ncpus < 0) { fprintf(stderr, "bad --cpus %s\n", cpu_list); return -1; }
        c->threads = c->ncpus;   /* an explicit list wins over --threads */
    }
    if (c->nt_payload_bytes && (c->actor != ACT_HOST || !c->use_nt || c->dir != DIR_WR)) {
        fprintf(stderr, "--nt-payload-bytes requires host --nt --dir wr\n"); return -1;
    }
    if (c->actor == ACT_HOST) {
        if (c->threads < 1 || c->threads > BW_MAX_THREADS) {
            fprintf(stderr, "--threads must be 1..%d\n", BW_MAX_THREADS);
            return -1;
        }
        if (c->duration_ms < 1) { fprintf(stderr, "--duration-ms must be >= 1\n"); return -1; }
        if (c->nt_fence_bytes) {
            if (!c->use_nt || c->nt_fence_bytes < BW_LINE ||
                c->nt_fence_bytes % BW_LINE) {
                fprintf(stderr, "--nt-fence-bytes needs --nt and a multiple of 64\n");
                return -1;
            }
        }
        if (c->serialize)
            fprintf(stderr, "[warn] --serialize is a TGEN mode bit; it does nothing "
                            "for --actor host\n");
        if (c->cold_settle_us < 0) {
            fprintf(stderr, "--cold-settle-us must be >= 0\n"); return -1; }
        if (c->cold_settle_us > 0 && !c->cold_pass) {
            fprintf(stderr, "--cold-settle-us needs --cold-pass\n"); return -1; }
        /* HERE and not with the other --conductor-cpu checks above: the worker
         * list is only resolved a few lines up. Catching it at parse time
         * matters because the alternative is finding out after the holder
         * threads and the buffer are already up. An IMPLICIT worker list
         * (--op-socket + --threads) is still only known inside
         * bw_host_stream, which refuses the collision there. */
        for (int i = 0; c->cond_cpu > 0 && i < c->ncpus; i++) {
            if (c->cpus[i] == c->cond_cpu) {
                fprintf(stderr, "REFUSED: --conductor-cpu %d is also in "
                        "--cpus; the conductor spins hot for the whole timed "
                        "pass, so that worker's pass would read low\n",
                        c->cond_cpu);
                return -1;
            }
        }
    } else if (c->cold_pass || c->cold_settle_us) {
        fprintf(stderr, "--cold-pass applies to --actor host only "
                        "(the device side has --repeat-with-setup)\n");
        return -1;
    }

    /* ---- the windowed cold loop (ds 2026-09-11-cold-read-window §8) ------ */
    if (c->cold_phase < 0) {
        if (c->cold_drain_us || c->cold_warmup_ms >= 0 || c->cold_out ||
            c->cold_switch_given || c->cold_alt_axis) {
            fprintf(stderr, "--cold-read-drain-us / --cold-warmup-ms / --cold-out / "
                            "--cold-counter-switch / --cold-alt-settle-us / "
                            "--cold-alt-drain-us need --cold-counter-phase\n");
            return -1;
        }
        return 0;
    }
    if (c->cold_switch_given && c->cold_phase == BW_CW_NONE) {
        fprintf(stderr, "REFUSED: --cold-counter-switch with --cold-counter-phase "
                        "none: that construction opens no counter to switch\n");
        return -1;
    }
    if (c->cold_alt_axis) {
        /* The odd rounds must still have a window to count: a paired tail of
         * 0 us is the not_sampled case again, half the time. */
        const int as = c->cold_alt_axis == 1 ? c->cold_alt_us : c->cold_settle_us;
        const int ad = c->cold_alt_axis == 2 ? c->cold_alt_us : c->cold_drain_us;
        if (bw_cw_phase_empty(c->cold_phase, as, ad)) {
            fprintf(stderr, "REFUSED: the alternative rounds give "
                            "--cold-counter-phase %s a 0 us window (ds §4: "
                            "not_sampled)\n", bw_cw_phase_name(c->cold_phase));
            return -1;
        }
    }
    /* Only the construction the ds measures: host cold-pass READS of host
     * DRAM with nothing placed first. Anything else would carry a phase label
     * for a loop the phase table does not describe. */
    if (c->actor != ACT_HOST || !c->cold_pass || c->dir != DIR_RD || c->use_nt) {
        fprintf(stderr, "REFUSED: --cold-counter-phase needs --actor host "
                        "--cold-pass --dir rd, without --nt\n");
        return -1;
    }
    if (c->is_hdm || (c->target_node != 0 && c->target_node != 1)) {
        fprintf(stderr, "REFUSED: --cold-counter-phase needs --target dram:0 or "
                        "dram:1\n");
        return -1;
    }
    if (strcmp(c->setup, "none") != 0) {
        fprintf(stderr, "REFUSED: --cold-counter-phase needs --setup none (every "
                        "other setup opens the BAR or places a state the first "
                        "flush destroys)\n");
        return -1;
    }
    /* A second handle on the same uncore boxes, or a bracket around the whole
     * call: either would put a wall_incl_flush number beside the phase one. */
    if (c->imc || c->imc_queue || c->pmon_group != BW_PMON_NONE ||
        c->core_pmon || c->trace_window > 0 || c->axi_sample) {
        fprintf(stderr, "REFUSED: --cold-counter-phase owns the home iMC + M2M "
                        "counters; drop --imc / --imc-queue / --pmon-group / "
                        "--core-pmon / --trace-window / --axi-sample\n");
        return -1;
    }
    if (c->ncpus <= 0 || c->cond_cpu <= 0) {
        fprintf(stderr, "REFUSED: --cold-counter-phase needs an explicit --cpus "
                        "list and --conductor-cpu. The run records its placement, "
                        "and the automatic conductor pick lands on a worker's SMT "
                        "sibling when the workers fill the socket (ds §3)\n");
        return -1;
    }
    if (bw_cw_phase_empty(c->cold_phase, c->cold_settle_us, c->cold_drain_us)) {
        fprintf(stderr, "REFUSED: --cold-counter-phase %s with a 0 us tail has no "
                        "window (ds §4: not_sampled, never a zero)\n",
                bw_cw_phase_name(c->cold_phase));
        return -1;
    }
    if (c->cold_warmup_ms < 0) c->cold_warmup_ms = 3000;   /* ds §3: >= 3 s */
    return 0;
}

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static void sleep_seconds(double s)
{
    if (s <= 0.0) return;
    struct timespec ts;
    ts.tv_sec  = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
        ;
}

/* cha_mon_stop() freezes the uncore and leaves it frozen. Every later
 * perf-uncore read on this machine then returns 0 with no error, which is the
 * single most confusing failure mode in this repo — so always clear it. */
static void pmon_unfreeze_global(void)
{
    static const int cores[2] = { BW_PMON_CORE_S0, BW_PMON_CORE_S1 };
    for (int i = 0; i < 2; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/cpu/%d/msr", cores[i]);
        int fd = open(path, O_WRONLY);
        if (fd < 0) {
            fprintf(stderr, "[warn] cannot open %s to clear the PMON freeze: %s\n",
                    path, strerror(errno));
            continue;
        }
        uint64_t zero = 0;
        if (pwrite(fd, &zero, sizeof(zero), BW_MSR_PMON_GBL_FRZ) != (ssize_t)sizeof(zero))
            fprintf(stderr, "[warn] failed to clear MSR 0x%x on cpu %d: %s\n",
                    BW_MSR_PMON_GBL_FRZ, cores[i], strerror(errno));
        close(fd);
    }
}

/* mkdir -p on the directory part of @file. */
static void mkdir_p_for_file(const char *file)
{
    char tmp[1024];
    size_t n = snprintf(tmp, sizeof(tmp), "%s", file);
    if (n >= sizeof(tmp)) return;
    char *slash = strrchr(tmp, '/');
    if (!slash) return;
    *slash = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}

/* Appending printf into a fixed buffer; silently stops at capacity. */
static void nappend(char *buf, size_t cap, size_t *off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void nappend(char *buf, size_t cap, size_t *off, const char *fmt, ...)
{
    if (*off >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    *off = (*off + (size_t)n < cap) ? *off + (size_t)n : cap;
}

/* ------------------------------------------------------------------ */
/* the in-fabric BSTAT witness                                          */
/* ------------------------------------------------------------------ */
/*
 * WHY EVERY DEVICE ROW CARRIES THIS NOW, not only the two-port ones.
 *
 * A device bandwidth number is under-determined without a witness. The repo
 * already insists on the iMC CAS witness for "did this reach DRAM"; BSTAT is
 * the other half — "was the generator the limiter, or was something pushing
 * back on it". They fail differently and neither substitutes for the other.
 *
 * The specific trap it closes is the one that inverted the dual-port verdict
 * once already (dualport_issue_rate.md §4): on an idle package the host uncore
 * cannot retire CXL.cache requests fast enough, the CXL IP backpressures the
 * generator's AR channel, and the rate drops ~20 % — stably, reproducibly, and
 * with a stall signature that looks exactly like a shared issue slot. The tell
 * is `ar_stall` on the nc ruler, which is 0 BY CONSTRUCTION on a healthy row
 * because RdCurr at one AR per cycle is the handshake maximum. Nothing else in
 * this harness can see it: TGEN_DBG_AXI_CHAN samples port 1 only, and the
 * completion status is SUCCESS either way.
 *
 * Two more things ride along for free. `rd_inflight_max` catches a leaked
 * TGEN_MODE[0] (SERIALIZE), which pins each port to one outstanding request
 * and collapses the rate while every identity still holds and the batch still
 * reports SUCCESS — there is no other tell. And `bstat_mops` is an ACHIEVED
 * rate read from in-fabric counters, independent of the task cycle counter the
 * headline rate is derived from, so the two disagreeing is itself information.
 *
 * FRAME WARNING, and it is why bstat_mops is not the headline: BAT_CYCLES runs
 * from the arm to the shutter, so it spans the host requeue gaps BETWEEN tasks
 * and a trailing MMIO round trip. It is therefore a WALL-frame lower bound,
 * comparable to mops_wall and NOT to complete_mops (the hardware frame).
 */
static void bw_note_bstat(char *notes, size_t cap, size_t *no,
                          const bw_dev_res_t *dev)
{
    char why[192];
    tgen_p0_verdict_t v;
    int p;

    if (!dev->bstat_ok) {
        nappend(notes, cap, no, ";bstat_ok=0");
        return;
    }
    nappend(notes, cap, no, ";bstat_ok=1");

    /* The identity check FIRST, because it is a gate and not a datum: the
     * counters must satisfy st_idle+st_exec+st_wait+st_push == bat_cycles and
     * fire == valid-stall per channel. A row that fails it is not a
     * measurement, and every number after this key is then suspect. */
    why[0] = '\0';
    if (tgen_bstat_check_identities(&dev->bstat, why, sizeof(why)) != 0)
        nappend(notes, cap, no, ";bstat_identities=FAIL:%s", why);

    nappend(notes, cap, no, ";bstat_ops_done=%llu;bstat_cycles=%llu"
                            ";bstat_mops=%.2f;bstat_rd_inflight_max=%llu",
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_BAT_OPS_DONE],
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_BAT_CYCLES],
            tgen_bstat_mops(&dev->bstat),
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_RD_INFLIGHT_MAX]);

    /* The OCCUPANCY INTEGRALS, added 2026-09-08 for the device_admission
     * window ds §5.1. acc / bat_cycles is `outstanding_mean` -- the measured
     * mean number of AXI requests accepted-but-not-completed, which is the
     * quantity a window cap is supposed to control and the only device-side
     * concurrency number that is a MEAN rather than a watermark. The max
     * already in the line is a watermark since CLEAR_ARM, not an interval max,
     * so the two are not interchangeable.
     *
     * The underflow flag rides with them because it is their gate: it is set
     * when a response arrived for a request the counter had already forgotten,
     * and it voids every occupancy figure in the batch. Emitting the integrals
     * without it would let a wrapped counter reach a figure. */
    nappend(notes, cap, no, ";bstat_rd_inflight_acc=%llu"
                            ";bstat_wr_inflight_acc=%llu"
                            ";bstat_wr_inflight_max=%llu"
                            ";bstat_inflight_underflow=%llu",
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_RD_INFLIGHT_ACC],
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_WR_INFLIGHT_ACC],
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_WR_INFLIGHT_MAX],
            (unsigned long long)dev->bstat.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]);

    /* Per port, and per channel by direction: AR for a read row, AW+W for a
     * write row. Writing both directions unconditionally would double the key
     * count on a notes field that already truncates. */
    for (p = 1; p >= 0; p--) {
        uint64_t arv = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_AR,
                                     TGEN_BSTAT_VALID);
        uint64_t ars = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_AR,
                                     TGEN_BSTAT_STALL);
        uint64_t arf = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_AR,
                                     TGEN_BSTAT_FIRE);
        uint64_t awv = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_AW,
                                     TGEN_BSTAT_VALID);
        uint64_t aws = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_AW,
                                     TGEN_BSTAT_STALL);
        uint64_t awf = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_AW,
                                     TGEN_BSTAT_FIRE);

        if (arv)
            nappend(notes, cap, no,
                    ";bstat_p%d_ar_valid=%llu;bstat_p%d_ar_stall=%llu"
                    ";bstat_p%d_ar_fire=%llu;bstat_p%d_ar_stall_frac=%.4f",
                    p, (unsigned long long)arv, p, (unsigned long long)ars,
                    p, (unsigned long long)arf, p, (double)ars / (double)arv);
        if (awv) {
            /* The W channel too, and only on a write row. AW and W are
             * separately backpressured, and which of the two is refused says
             * different things: AW-refused is an address/ordering-side limit
             * (the IP's write-request arbiter), W-refused is a data-side one
             * (512-bit beats, which two ports could only saturate at 51.2
             * GB/s). Reading a flat write rate without this pair localizes
             * nothing. */
            uint64_t wv = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_W,
                                        TGEN_BSTAT_VALID);
            uint64_t ws = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_W,
                                        TGEN_BSTAT_STALL);
            uint64_t wf = tgen_bstat_ch(&dev->bstat, p, TGEN_BSTAT_CH_W,
                                        TGEN_BSTAT_FIRE);
            nappend(notes, cap, no,
                    ";bstat_p%d_aw_valid=%llu;bstat_p%d_aw_stall=%llu"
                    ";bstat_p%d_aw_fire=%llu;bstat_p%d_aw_stall_frac=%.4f",
                    p, (unsigned long long)awv, p, (unsigned long long)aws,
                    p, (unsigned long long)awf, p, (double)aws / (double)awv);
            if (wv)
                nappend(notes, cap, no,
                        ";bstat_p%d_w_valid=%llu;bstat_p%d_w_stall=%llu"
                        ";bstat_p%d_w_fire=%llu;bstat_p%d_w_stall_frac=%.4f",
                        p, (unsigned long long)wv, p, (unsigned long long)ws,
                        p, (unsigned long long)wf, p, (double)ws / (double)wv);
            /* B too, so a write row can be checked AW = W = B per port (ds
             * 2026-09-11 §5). The aggregate ops_done cannot say WHICH port
             * lost a response, and a partial-write row is gated per port. */
            nappend(notes, cap, no, ";bstat_p%d_b_fire=%llu", p,
                    (unsigned long long)tgen_bstat_ch(&dev->bstat, p,
                                                      TGEN_BSTAT_CH_B,
                                                      TGEN_BSTAT_FIRE));
        }
        /* NOT ";bstat_p%d=" — that is the engagement verdict's key, and two
         * entries with the same key in one notes field make the row's meaning
         * depend on which one the parser keeps. A single-port row hits exactly
         * this: port 0 is silent AND its verdict is never_offered. */
        if (!arv && !awv)
            nappend(notes, cap, no, ";bstat_p%d_silent=1", p);
    }

    /* The port-0 engagement verdict. It exists because valid=0 (a host or RTL
     * configuration bug — discard the row) and valid>0 with fire~0 (a real
     * DCOH refusal — a finding about the IP) are indistinguishable to every
     * other check, and they have opposite consequences. */
    v = tgen_bstat_p0_engaged(&dev->bstat, NULL, 0);
    nappend(notes, cap, no, ";bstat_p0=%s",
            v == TGEN_P0_ENGAGED            ? "engaged"
          : v == TGEN_P0_REFUSED_DOWNSTREAM ? "refused_downstream"
                                            : "never_offered");
}

/* ------------------------------------------------------------------ */
/* CSV emission                                                        */
/* ------------------------------------------------------------------ */

static const char BW_CSV_HEADER[] =
    "case,topology,hint,state_setup,times,lines,working_set_bytes,seconds,"
    "issued_ops,completed_ops,issue_mops,complete_mops,equiv_gibs,"
    "p50_issue_complete_ns,p95_issue_complete_ns,p99_issue_complete_ns,"
    "cha_tor_inserts,cha_tor_occupancy,sf_lookup,dir_lookup,snoops_sent,"
    "snoop_resp_lnd,upi_traffic,clst_h2d,hdm_ar,hdm_aw,notes\n";

static void csv_write_quoted(FILE *f, const char *s)
{
    if (!s) return;
    if (!strpbrk(s, ",\"\n")) { fputs(s, f); return; }
    fputc('"', f);
    for (const char *p = s; *p; p++) {
        if (*p == '"') fputc('"', f);   /* RFC4180 doubling */
        fputc(*p, f);
    }
    fputc('"', f);
}

static void csv_s(FILE *f, const char *s) { csv_write_quoted(f, s); fputc(',', f); }
static void csv_u(FILE *f, int have, uint64_t v)
{
    if (have) fprintf(f, "%" PRIu64, v);
    fputc(',', f);
}
static void csv_f(FILE *f, int have, double v, int prec)
{
    if (have) fprintf(f, "%.*f", prec, v);
    fputc(',', f);
}

/* Every measured value the row can carry. `have_*` distinguishes "measured 0"
 * from "not measured" — the latter is written as an empty field. */
typedef struct {
    const char *case_name;
    const char *topology;
    const char *hint;
    const char *state_setup;

    int      have_times;      uint64_t times;
    uint64_t lines;
    uint64_t working_set_bytes;
    double   seconds;

    int      have_issued;     uint64_t issued_ops;
    uint64_t completed_ops;
    int      have_issue_mops; double issue_mops;
    double   complete_mops;
    double   equiv_gibs;

    int      have_lat;        double p50_ns, p95_ns, p99_ns;

    int      have_pmon;       bw_pmon_res_t pmon;

    const char *notes;
} bw_row_t;

static int csv_append(const char *path, const bw_row_t *r)
{
    mkdir_p_for_file(path);
    FILE *f = fopen(path, "a+");
    if (!f) {
        fprintf(stderr, "[csv] cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    /* Lock before sizing: a concurrent sweeper process must not race us into
     * writing the header twice (or not at all). */
    if (flock(fileno(f), LOCK_EX) != 0)
        fprintf(stderr, "[warn] flock(%s) failed: %s\n", path, strerror(errno));

    if (fseek(f, 0, SEEK_END) == 0 && ftell(f) <= 0)
        fputs(BW_CSV_HEADER, f);

    csv_s(f, r->case_name);
    csv_s(f, r->topology);
    csv_s(f, r->hint);
    csv_s(f, r->state_setup);
    csv_u(f, r->have_times, r->times);
    csv_u(f, 1, r->lines);
    csv_u(f, 1, r->working_set_bytes);
    csv_f(f, 1, r->seconds, 6);
    csv_u(f, r->have_issued, r->issued_ops);
    csv_u(f, 1, r->completed_ops);
    csv_f(f, r->have_issue_mops, r->issue_mops, 4);
    csv_f(f, 1, r->complete_mops, 4);
    csv_f(f, 1, r->equiv_gibs, 4);
    csv_f(f, r->have_lat, r->p50_ns, 1);
    csv_f(f, r->have_lat, r->p95_ns, 1);
    csv_f(f, r->have_lat, r->p99_ns, 1);

    /* bw_pmon_map marks a slot the running group does not carry with -1.0;
     * that is "not measured", so it must land in the CSV as an empty field. */
    const double *pm[6] = {
        &r->pmon.tor_inserts, &r->pmon.tor_occupancy, &r->pmon.sf_lookup,
        &r->pmon.dir_lookup,  &r->pmon.snoops_sent,   &r->pmon.snoop_resp_lnd,
    };
    for (int i = 0; i < 6; i++) {
        int have = r->have_pmon && r->pmon.valid && *pm[i] >= 0.0;
        csv_f(f, have, *pm[i], 2);
    }

    /* upi_traffic, clst_h2d, hdm_ar, hdm_aw: not instrumented in this binary. */
    fputs(",,,,", f);

    csv_write_quoted(f, r->notes);
    fputc('\n', f);

    fflush(f);
    flock(fileno(f), LOCK_UN);
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ */
/* PMON WORK / IDLE windows                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t v[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS];
    int      nsock;
    int      ok;
} pmon_snap_t;

static cha_mon_t *pmon_window_begin(int group)
{
    cha_mon_cfg_t mc = {
        .core_s0        = BW_PMON_CORE_S0,
        .core_s1        = BW_PMON_CORE_S1,
        .interval_ms    = BW_PMON_INTERVAL_MS,
        .row_log        = NULL,
        .row_log_header = 0,
    };
    cha_mon_t *m = cha_mon_start_ex(&mc, BW_PMON_GROUPS[group], CHA_MON_MAX_EVENTS);
    if (!m)
        fprintf(stderr, "[warn] cha_mon_start_ex(group=%d) failed: %s\n",
                group, strerror(errno));
    return m;
}

static void pmon_window_end(cha_mon_t *m, pmon_snap_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!m) return;
    /* Read the counters synchronously, right here, right now: no settle wait
     * (so the window boundary is exactly where the stream stopped) and no
     * background sampler traffic inside the window. See BW_PMON_INTERVAL_MS. */
    out->nsock = cha_mon_num_sockets(m);
    cha_mon_read_now(m, out->v);
    cha_mon_stop(m);
    out->ok = 1;
}

/* ------------------------------------------------------------------ */
/* naming                                                              */
/* ------------------------------------------------------------------ */

static void make_topology(const cfg_t *c, char *buf, size_t n)
{
    if (c->actor == ACT_DEVICE && c->is_hdm)
        snprintf(buf, n, "dev->hdm");
    else if (c->actor == ACT_DEVICE)
        snprintf(buf, n, "dev->dram_s%d", c->target_node);
    else if (c->is_hdm)
        snprintf(buf, n, "s%d->hdm", c->op_socket);
    else
        snprintf(buf, n, "s%d->dram_s%d", c->op_socket, c->target_node);
}

static void make_case(const cfg_t *c, char *buf, size_t n)
{
    if (c->case_name) { snprintf(buf, n, "%s", c->case_name); return; }
    char setup[64];
    snprintf(setup, sizeof(setup), "%s", c->setup);
    for (char *p = setup; *p; p++) if (*p == ':') *p = '_';
    const char *tgt = c->is_hdm ? "hdm" : (c->target_node == 0 ? "dram_s0" : "dram_s1");
    if (c->actor == ACT_DEVICE)
        snprintf(buf, n, "device.%s_%s.%s.%s",
                 c->dir == DIR_RD ? "rd" : "wr", c->hint_name, tgt, setup);
    else
        snprintf(buf, n, "host.%s%s.%s.%s",
                 c->dir == DIR_RD ? "rd" : "wr", c->use_nt ? "_nt" : "", tgt, setup);
}

/* Per-task TIMES the device engine will actually use is bw_dev_max_task(); it
 * is derived from the real task generator so the two cannot drift apart. */

/* Name the chunks that failed an HDM containment proof.
 *
 * bw_buf_pa_within_node() / _outside_node() answer yes / no / unreadable,
 * which is the right shape for a gate and useless in a bug report: a bare
 * "REFUSED" leaves the operator guessing between a drifted allocator, the
 * wrong node, and an unreadable block map — three different fixes. So print
 * the node's physical window and every chunk against it, marking the
 * offenders. Read-only sysfs, no MMIO, safe on any path including one that is
 * about to abort.
 *
 * @want_inside mirrors the polarity of bw_buf_pa_check(): 1 = every chunk was
 * supposed to be inside the window (the HDM row), 0 = no chunk was allowed to
 * touch it (the host-DRAM negative control). It exists because the same chunk
 * is the offender in one case and the correct answer in the other.
 */
static void report_hdm_pa_mismatch(const bw_buf_t *b, int node, int want_inside)
{
    uint64_t lo[BW_PA_MAX_RANGES], hi[BW_PA_MAX_RANGES];
    int n = bw_node_pa_ranges(node, lo, hi, BW_PA_MAX_RANGES);

    if (n < 0) {
        fprintf(stderr, "  node %d physical window: UNREADABLE "
                "(/sys/devices/system/node/node%d/memory*)\n", node, node);
        return;
    }
    fprintf(stderr, "  node %d physical window (%d range%s), chunks must be %s:\n",
            node, n, n == 1 ? "" : "s",
            want_inside ? "wholly INSIDE" : "wholly OUTSIDE");
    for (int i = 0; i < n; i++)
        fprintf(stderr, "    [0x%016" PRIx64 ", 0x%016" PRIx64 ")\n", lo[i], hi[i]);

    if (!b) return;
    fprintf(stderr, "  buffer chunks:\n");
    for (int c = 0; c < b->nchunks; c++) {
        uint64_t a = b->chunks[c].phys;
        uint64_t z = a + (uint64_t)b->chunks[c].bytes;
        int inside = 0, overlaps = 0;
        for (int i = 0; i < n; i++) {
            if (a >= lo[i] && z <= hi[i]) inside = 1;
            if (a < hi[i] && z > lo[i])   overlaps = 1;
        }
        int ok = want_inside ? inside : !overlaps;
        fprintf(stderr, "    [0x%016" PRIx64 ", 0x%016" PRIx64 ")  %s\n", a, z,
                ok ? "ok" : (overlaps && !inside ? "*** STRADDLES THE BOUNDARY ***"
                                                 : "*** WRONG SIDE ***"));
    }
}

/* ---- the mandatory post-run DCOH device-cache flush --------------------- */
/*
 * THIS IS A CORRECTNESS REQUIREMENT, NOT HYGIENE, and it is the one duty the
 * host owes the hardware that the hardware cannot enforce.
 *
 * Under device bias the device resolves coherence locally, so the host has no
 * record of what the DCOH ended up holding. Intel R-Tile CXL IP User Guide
 * §2.2.2.3 (p20): device-bias lines left valid or dirty in the device cache,
 * followed by a host access to that range, "may cause coherency corruption in
 * the HDM address space". The residue is created BY THE TIMED RUN, so the
 * setup-time flush that bw_setup_state() issues for `cold_hdm` does not cover
 * it — that one cleans before the cell, leaving the last cell's residue for
 * whichever cell (or host process) touches those pages next.
 *
 * Three things make it un-skippable:
 *   - the trigger is c->device_bias, the TYPED flag, not the resolved
 *     d2h_bypass. A cell that was refused after the BAR was opened, or that
 *     died before the bit was even derived, is exactly the cell least likely
 *     to have left a clean device — so the flush must not depend on a value
 *     computed halfway down main().
 *   - it is called on the normal path (so its verdict reaches the CSV notes)
 *     AND from the out: unwind (so every early return and every goto out is
 *     covered); @f->done makes the second call a no-op after the first.
 *   - a failure is a warning, never a change to rc. rc already carries the
 *     cell's verdict, and a wedged FSM is reported by the stream error; what
 *     this adds is the flush's own status in the row.
 *
 * The ordinary device->HDM path (no device bias) gets the same flush as
 * hygiene: it leaves the HDM$ in a known state for the next cell, which is
 * the same reason `cold_hdm` exists.
 */
typedef struct {
    int           done;     /* the call has been made (success or not)      */
    int           rc;       /* tgen_ext_flush_dev return                    */
    tgen_status_t st;
} dev_flush_t;

static void post_run_dev_flush(tgen_handle_t *h, int tgen_opened,
                               const cfg_t *c, dev_flush_t *f)
{
    if (f->done) return;
    if (!tgen_opened || c->actor != ACT_DEVICE) return;
    if (!c->device_bias && !c->is_hdm) return;

    f->done = 1;
    f->st   = TGEN_STATUS_INVALID;
    f->rc   = tgen_ext_flush_dev(h, &f->st);
    if (f->rc != 0)
        fprintf(stderr, "[warn] post-run EXT_FLUSH_DEV failed (status %s)%s\n",
                tgen_status_str(f->st),
                c->device_bias ? " — DEVICE-BIAS RESIDUE MAY REMAIN IN THE DCOH; "
                                 "do not let the host touch this HDM range until "
                                 "the device is reset" : "");
    else
        printf("  [flush] post-run DCOH device-cache flush: %s\n",
               tgen_status_str(f->st));
}

/* ---- the post-run DCOH HOST-cache flush for allocating hints ------------ */
/*
 * The twin of post_run_dev_flush() for host memory.  nc / nc_push leave the
 * DCOH empty; shared / owned reads and the owned write (RdOwnNoData) do not,
 * and neither host_dirty_split nor host_dirty_shard flushes at setup time
 * (only `cold` / `cold_hdm` do, bw_setup_state()).  Without this the last
 * pass's residue -- up to the DCOH's 256 KiB of Modified lines -- outlives the
 * window's free, and a recycled page then carries a device-held copy.
 * Spec: doc/specs/2026-09-02-wr-saturation-ds.zh.md §10.
 *
 * The `host_flush_post` key it puts on the row is a CONTRACT, not a log line:
 * python/experiments/wr_saturation/run_wr_saturation.py refuses to launch an
 * owned cell unless `strings bin/bw_run` finds it, and the ds §10 gate G_FLUSH
 * invalidates any owned cell whose row does not read `ok`.
 */
typedef struct {
    int           done;
    int           rc;
    tgen_status_t st;
} host_flush_t;

static void post_run_host_flush(tgen_handle_t *h, int tgen_opened,
                                const cfg_t *c, host_flush_t *f)
{
    if (f->done) return;
    if (!tgen_opened || c->actor != ACT_DEVICE || c->is_hdm) return;
    if (!bw_hint_allocates(c->dir == DIR_WR, c->hint4) &&
        !(c->p0_dir >= 0 && bw_hint_allocates(c->p0_dir == DIR_WR, c->p0_hint4)))
        return;

    f->done = 1;
    f->st   = TGEN_STATUS_INVALID;
    f->rc   = tgen_ext_flush_host(h, &f->st);
    if (f->rc != 0)
        fprintf(stderr, "[warn] post-run EXT_FLUSH_HOST failed (status %s) - "
                "DCOH-held copies of this window may survive its free\n",
                tgen_status_str(f->st));
    else
        printf("  [flush] post-run DCOH host-cache flush: %s\n",
               tgen_status_str(f->st));
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

/* ---- host --repeat-with-setup: the two per-round callbacks --------------- *
 *
 * bw_host_stream() owns the round loop (the workers must not be re-ramped R
 * times), so the two things bw_run wants per round come back out through
 * these. @setup rebuilds the holder state on its OWN live threads; @mark
 * brackets the iMC counters around the timed pass and NOTHING else, so the
 * holder's rebuild writes -- one store to every line of the window, R times --
 * never land in the stream's CAS/op, which is the whole location witness.
 * ------------------------------------------------------------------------- */
typedef struct {
    bw_holder_t  *holder;
    const bw_buf_t *invalidate_buf;
    bw_imc_t     *imc;
    int           imc_ok;      /* cleared for good on the first failed read */
    bw_imc_res_t  p0;
    double        rep_rd, rep_wr;
    int           rep_n;
    /* What ready_mark re-zeros: every counter this run brackets around the
     * whole stream call.  Pointers, because they are main()'s locals. */
    bw_imc_res_t       *w0_imc;
    int                *w0_imc_ok;
    bw_imc_queue_t     *imcq;
    bw_imc_queue_res_t *w0_imcq;
    int                *w0_imcq_ok;
    bw_core_pend_t     *corep;
    bw_core_pend_res_t *w0_corep;
    int                *w0_corep_ok;
} host_round_ctx_t;

static int host_round_setup(void *v)
{
    host_round_ctx_t *x = (host_round_ctx_t *)v;
    if (x->holder) return bw_holder_reestablish(x->holder);
    return x->invalidate_buf ? bw_host_invalidate(x->invalidate_buf) : 0;
}

/* The workers have pinned and ramped; nothing measured has happened yet.
 * bw_pin_and_ramp() raises the P-state by RUNNING A LOAD LOOP, so a per-cpu
 * counter opened before the stream has already collected tens of thousands of
 * the ramp's own retired loads per worker -- a fixed offset that swamps a
 * short cell and hides in a long one.  The reported wall window starts here
 * too, so this is where the counters have to start. */
static void host_ready_mark(void *v)
{
    host_round_ctx_t *x = (host_round_ctx_t *)v;
    if (x->imc   && x->w0_imc   && *x->w0_imc_ok)
        *x->w0_imc_ok   = (bw_imc_read(x->imc, x->w0_imc) == 0);
    if (x->imcq  && x->w0_imcq  && *x->w0_imcq_ok)
        *x->w0_imcq_ok  = (bw_imc_queue_read(x->imcq, x->w0_imcq) == 0);
    if (x->corep && x->w0_corep && *x->w0_corep_ok)
        *x->w0_corep_ok = (bw_core_pend_read(x->corep, x->w0_corep) == 0);
    x->imc_ok = x->imc ? *x->w0_imc_ok : 0;
}

static void host_round_mark(void *v, int begin)
{
    host_round_ctx_t *x = (host_round_ctx_t *)v;
    if (!x->imc || !x->imc_ok) return;
    if (begin) {
        x->imc_ok = (bw_imc_read(x->imc, &x->p0) == 0);
        return;
    }
    bw_imc_res_t p1;
    if (bw_imc_read(x->imc, &p1) != 0) { x->imc_ok = 0; return; }
    x->rep_rd += (double)p1.cas_read  - (double)x->p0.cas_read;
    x->rep_wr += (double)p1.cas_write - (double)x->p0.cas_write;
    x->rep_n++;
}

/* ---- --cold-counter-phase: the windowed cold loop ----------------------- *
 *
 * ds 2026-09-11-cold-read-window. bw_host_stream() owns the rounds and calls
 * back at every boundary; bw_coldwin owns the counters. This block wires the
 * two together, refuses a placement or page size the ds does not allow, and
 * writes the replay's three files only AFTER the stream returns -- the ds
 * keeps file I/O and printing out of the measured loop (§5.1).
 * ------------------------------------------------------------------------- */
typedef struct {
    bw_coldwin_t    *cw;       /* NULL under --cold-counter-phase none      */
    bw_cold_round_t *rec;      /* every round, WORK first, then IDLE        */
    size_t           n, cap;
    int              oom;
} cold_ctx_t;

static void cold_edge_cb(void *v, int k, int idle, uint64_t r)
{
    cold_ctx_t *x = (cold_ctx_t *)v;
    if (x->cw) bw_cw_edge(x->cw, k, idle, r);
}

/* Runs after a round's last boundary, outside every window, so the rare
 * realloc here cannot land inside a counted segment. */
static void cold_round_cb(void *v, const bw_cold_round_t *r)
{
    cold_ctx_t *x = (cold_ctx_t *)v;
    if (x->oom) return;
    if (x->n == x->cap) {
        size_t nc = x->cap ? 2 * x->cap : 512;
        bw_cold_round_t *p = realloc(x->rec, nc * sizeof(*p));
        if (!p) { x->oom = 1; return; }
        x->rec = p;
        x->cap = nc;
    }
    x->rec[x->n++] = *r;
}

static int cold_write_rounds(const cold_ctx_t *x, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[cold] cannot write %s: %s\n", path, strerror(errno)); return -1; }
    fprintf(f, "kind,round,flush_t0,flush_t1,flush_tail_t0,flush_tail_t1,"
               "read_t0,read_t1,read_tail_t0,read_tail_t1,edge0_s,edge1_s,"
               "edge2_s,edge3_s,edge4_s,read_blocks,flush_to_read_s,"
               "settle_us,drain_us\n");
    for (size_t i = 0; i < x->n; i++) {
        const bw_cold_round_t *r = &x->rec[i];
        fprintf(f, "%s,%" PRIu64, r->idle ? "idle" : "work", r->round);
        for (int k = 0; k < BW_COLD_NSEG; k++)
            fprintf(f, ",%.9f,%.9f", r->seg_t0[k], r->seg_t1[k]);
        for (int k = 0; k < BW_COLD_NBOUND; k++)
            fprintf(f, ",%.9f", r->edge_s[k]);
        /* The ACTUAL flush -> read gap: settle plus whatever the two hooks
         * around it cost this round (ds §5.1 "实际 flush→read 间隔"), and the
         * two gaps the round asked for (they alternate under ds §4 B2). */
        fprintf(f, ",%" PRIu64 ",%.9f,%d,%d\n", r->read_blocks,
                r->seg_t0[BW_COLD_SEG_READ] - r->seg_t1[BW_COLD_SEG_FLUSH],
                r->settle_us, r->drain_us);
    }
    int rc = ferror(f) ? -1 : 0;
    if (fclose(f) != 0) rc = -1;
    if (x->oom) {
        fprintf(stderr, "[cold] the round log ran out of memory; %s is TRUNCATED\n", path);
        rc = -1;
    }
    return rc;
}

static int cold_write_summary(const cfg_t *c, const bw_buf_t *buf,
                              const int *cpus, int n, int cond_pkg,
                              const bw_host_res_t *h, const cold_ctx_t *x,
                              int stream_rc, const char *casename,
                              const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[cold] cannot write %s: %s\n", path, strerror(errno)); return -1; }
    const uint64_t read_ops  = h->bytes_done / BW_LINE;
    const uint64_t flush_ops = h->rounds * (h->cold_blocks_per_round * 4096u / BW_LINE);
    fprintf(f, "{\n\"schema\": 1, \"tool\": \"bw_run\", \"case\": \"%s\",\n", casename);
    fprintf(f, "\"mode\": \"%s\", \"phase\": \"%s\", \"stream_rc\": %d,\n",
            x->cw ? "pmon" : "timing_only", bw_cw_phase_name(c->cold_phase), stream_rc);
    fprintf(f, "\"requester_socket\": %d, \"home_socket\": %d, \"target_node\": %d,\n",
            c->op_socket, c->target_node, c->target_node);
    fprintf(f, "\"threads\": %d, \"cpus\": [", n);
    for (int i = 0; i < n; i++) fprintf(f, "%s%d", i ? ", " : "", cpus[i]);
    fprintf(f, "],\n\"cpu_pkg\": [");
    for (int i = 0; i < n; i++) {
        int p = -1, k = -1; (void)bw_cw_cpu_topo(cpus[i], &p, &k);
        fprintf(f, "%s%d", i ? ", " : "", p);
    }
    fprintf(f, "],\n\"cpu_core\": [");
    for (int i = 0; i < n; i++) {
        int p = -1, k = -1; (void)bw_cw_cpu_topo(cpus[i], &p, &k);
        fprintf(f, "%s%d", i ? ", " : "", k);
    }
    fprintf(f, "],\n\"cond_cpu_want\": %d, \"cond_cpu\": %d, \"cond_pkg\": %d,\n",
            c->cond_cpu, h->cond_cpu, cond_pkg);
    fprintf(f, "\"ws_bytes\": %" PRIu64 ", \"page_bytes\": %zu, \"hugetlb\": %d, "
               "\"buf_node\": %d, \"chunks\": %d, \"max_chunk_bytes\": %zu,\n",
            c->ws_bytes, buf->hp_bytes, buf->used_hugetlb, buf->node,
            buf->nchunks, buf->max_chunk_bytes);
    fprintf(f, "\"settle_us\": %d, \"drain_us\": %d, \"warmup_ms\": %d, "
               "\"duration_ms\": %d,\n",
            c->cold_settle_us, c->cold_drain_us, c->cold_warmup_ms, c->duration_ms);
    fprintf(f, "\"rounds\": %" PRIu64 ", \"idle_rounds\": %" PRIu64
               ", \"warmup_rounds\": %" PRIu64 ", \"warmup_s\": %.9f,\n",
            h->rounds, h->idle_rounds, h->cold_warmup_rounds, h->cold_warmup_s);
    fprintf(f, "\"blocks_per_round\": %" PRIu64 ", \"short_rounds\": %" PRIu64
               ", \"bytes_done\": %" PRIu64 ", \"read_ops\": %" PRIu64
               ", \"flush_ops\": %" PRIu64 ",\n",
            h->cold_blocks_per_round, h->cold_short_rounds, h->bytes_done,
            read_ops, flush_ops);
    fprintf(f, "\"read_s\": %.9f, \"flush_s\": %.9f, \"flush_tail_s\": %.9f, "
               "\"read_tail_s\": %.9f, \"edge_s\": %.9f, \"cycle_s\": %.9f, "
               "\"untimed_s\": %.9f, \"wall_s\": %.9f,\n",
            h->seconds, h->cold_seg_s[BW_COLD_SEG_FLUSH],
            h->cold_seg_s[BW_COLD_SEG_FLUSH_TAIL],
            h->cold_seg_s[BW_COLD_SEG_READ_TAIL], h->cold_edge_s,
            h->meas_wall_seconds, h->flush_seconds, h->wall_seconds);
    fprintf(f, "\"idle_flush_s\": %.9f, \"idle_flush_tail_s\": %.9f, "
               "\"idle_read_s\": %.9f, \"idle_read_tail_s\": %.9f, "
               "\"idle_edge_s\": %.9f, \"idle_wall_s\": %.9f,\n",
            h->idle_seg_s[BW_COLD_SEG_FLUSH], h->idle_seg_s[BW_COLD_SEG_FLUSH_TAIL],
            h->idle_seg_s[BW_COLD_SEG_READ], h->idle_seg_s[BW_COLD_SEG_READ_TAIL],
            h->idle_edge_s, h->idle_wall_s);
    fprintf(f, "\"busy_mean_s\": %.9f, \"busy_min_s\": %.9f, \"busy_max_s\": %.9f,\n",
            h->busy_mean_s, h->busy_min_s, h->busy_max_s);
    /* ds §2: 64 x read_ops / read_s / 1e9, decimal GB/s. */
    fprintf(f, "\"read_bw_GBs\": %.9f,\n",
            h->seconds > 0.0 ? (double)h->bytes_done / h->seconds / 1e9 : 0.0);
    fprintf(f, "\"windows_work\": %" PRIu64 ", \"windows_idle\": %" PRIu64
               ", \"ioctl_short\": %" PRIu64 ", \"g1_ok\": %s,\n",
            /* ALL windows of each kind: under ds §4 B2 the odd rounds land in
             * the _ALT accumulators, and G2 checks this total against the
             * rounds. The per-arm split is in "arms". */
            bw_cw_windows(x->cw, BW_CW_KIND_WORK) + bw_cw_windows(x->cw, BW_CW_KIND_WORK_ALT),
            bw_cw_windows(x->cw, BW_CW_KIND_IDLE) + bw_cw_windows(x->cw, BW_CW_KIND_IDLE_ALT),
            bw_cw_ioctl_short(x->cw),
            x->cw ? (bw_cw_g1_ok(x->cw, 0.99) ? "1" : "0") : "null");
    /* ds §4 B2: the two arms of a paired process, each from its own rounds.
     * Even rounds are `base` (the --cold-settle-us / --cold-read-drain-us
     * values), odd rounds `alt`. The gap is a mean, not a median -- the
     * per-round values are in rounds.csv for anything finer. */
    if (c->cold_alt_axis) {
        const uint64_t ops_round = h->cold_blocks_per_round * 4096u / BW_LINE;
        fprintf(f, "\"arms\": {");
        for (int arm = 0; arm < 2; arm++) {
            uint64_t n = 0, ni = 0, blocks = 0;
            double rs = 0.0, gap = 0.0;
            for (size_t i = 0; i < x->n; i++) {
                const bw_cold_round_t *r = &x->rec[i];
                if ((int)(r->round & 1u) != arm) continue;
                if (r->idle) { ni++; continue; }
                n++;
                blocks += r->read_blocks;
                rs  += r->seg_t1[BW_COLD_SEG_READ] - r->seg_t0[BW_COLD_SEG_READ];
                gap += r->seg_t0[BW_COLD_SEG_READ] - r->seg_t1[BW_COLD_SEG_FLUSH];
            }
            const uint64_t rops = blocks * 4096u / BW_LINE;
            const int su = (arm && c->cold_alt_axis == 1) ? c->cold_alt_us : c->cold_settle_us;
            const int du = (arm && c->cold_alt_axis == 2) ? c->cold_alt_us : c->cold_drain_us;
            fprintf(f, "%s\n  \"%s\": {\"settle_us\": %d, \"drain_us\": %d, "
                       "\"rounds\": %" PRIu64 ", \"idle_rounds\": %" PRIu64
                       ", \"read_ops\": %" PRIu64 ", \"flush_ops\": %" PRIu64
                       ", \"read_s\": %.9f, \"read_bw_GBs\": %.9f"
                       ", \"gap_mean_s\": %.9f, \"windows_work\": %" PRIu64
                       ", \"windows_idle\": %" PRIu64 "}",
                    arm ? "," : "", arm ? "alt" : "base", su, du, n, ni, rops,
                    n * ops_round, rs,
                    rs > 0.0 ? (double)rops * BW_LINE / rs / 1e9 : 0.0,
                    n ? gap / (double)n : 0.0,
                    bw_cw_windows(x->cw, arm ? BW_CW_KIND_WORK_ALT : BW_CW_KIND_WORK),
                    bw_cw_windows(x->cw, arm ? BW_CW_KIND_IDLE_ALT : BW_CW_KIND_IDLE));
        }
        fprintf(f, "\n},\n");
    }
    if (x->cw) bw_cw_json_counters(x->cw, f);
    else       fprintf(f, "\"paired\": %d, \"counters\": []", c->cold_alt_axis ? 1 : 0);
    fprintf(f, "\n}\n");
    int rc = ferror(f) ? -1 : 0;
    if (fclose(f) != 0) rc = -1;
    return rc;
}

/* The whole --cold-counter-phase replay. Returns bw_host_stream()'s rc, or
 * -1 when a check refused the run before anything was measured. */
static int cold_window_stream(const cfg_t *c, const bw_buf_t *buf,
                              const int *cpus, int n, bw_host_cfg_t *hcfg,
                              bw_host_res_t *hres, const char *casename)
{
    char why[256];
    int cond_pkg = -1;
    /* ds §3: distinct physical cores of the requester package, no SMT
     * sibling, and a conductor that shares a physical core with none of
     * them. A conductor on the other package is legal only when the workers
     * fill theirs; the row records cond_pkg and the reducer's G7 checks it. */
    if (bw_cw_check_placement(cpus, n, c->op_socket, c->cond_cpu, &cond_pkg,
                              why, sizeof(why)) != 0) {
        fprintf(stderr, "REFUSED: placement: %s\n", why);
        return -1;
    }
    /* ds §3: 2 MiB pages on the home node, verified, never a silent 4 KiB
     * fallback -- bw_alloc falls back on its own, so the check is here. */
    if (!buf->used_hugetlb || buf->hp_bytes != BW_HP_2M ||
        c->hp_bytes != BW_HP_2M || buf->node != c->target_node) {
        fprintf(stderr, "REFUSED: the buffer is on %s pages (hugetlb=%d) on node "
                "%d; --cold-counter-phase needs 2 MiB hugetlb pages on node %d\n",
                hp_str(buf->hp_bytes), buf->used_hugetlb, buf->node,
                c->target_node);
        return -1;
    }

    cold_ctx_t x;
    memset(&x, 0, sizeof(x));
    if (c->cold_phase != BW_CW_NONE) {
        /* An inherited MSR 0x2ff0 freeze gates these perf boxes too, and a
         * frozen box reads a clean, valid-looking zero on every window. */
        pmon_unfreeze_global();
        x.cw = bw_cw_open(c->target_node, c->cold_phase, c->cold_switch);
        if (!x.cw) {
            fprintf(stderr, "REFUSED: the home iMC / M2M counters of socket %d "
                    "could not all be opened\n", c->target_node);
            return -1;
        }
    }
    hcfg->cold_read_drain_us = c->cold_drain_us;
    hcfg->cold_warmup_ms     = c->cold_warmup_ms;
    hcfg->cold_idle_replay   = (x.cw != NULL);
    hcfg->cold_edge          = x.cw ? cold_edge_cb : NULL;
    hcfg->cold_round         = cold_round_cb;
    hcfg->cold_ctx           = &x;
    /* ds §4 B2: odd rounds take the alternative on ONE axis; the other axis
     * keeps its value, and the counters split by the same round parity. */
    hcfg->cold_alt_on        = (c->cold_alt_axis != 0);
    hcfg->cold_alt_settle_us = c->cold_alt_axis == 1 ? c->cold_alt_us : c->cold_settle_us;
    hcfg->cold_alt_drain_us  = c->cold_alt_axis == 2 ? c->cold_alt_us : c->cold_drain_us;
    if (x.cw && hcfg->cold_alt_on) bw_cw_set_paired(x.cw, 1);

    int rc = bw_host_stream(buf, hcfg, hres);

    /* ---- after the stream: files and prints only ------------------------- */
    if (c->cold_out) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/summary.json", c->cold_out);
        mkdir_p_for_file(p);
        if (cold_write_summary(c, buf, cpus, n, cond_pkg, hres, &x, rc,
                               casename, p) != 0 && rc == 0) rc = -1;
        snprintf(p, sizeof(p), "%s/rounds.csv", c->cold_out);
        if (cold_write_rounds(&x, p) != 0 && rc == 0) rc = -1;
        if (x.cw) {
            snprintf(p, sizeof(p), "%s/snaps.csv", c->cold_out);
            if (bw_cw_write_snaps_csv(x.cw, p) != 0 && rc == 0) rc = -1;
        }
    }
    printf("  cold window     : phase=%s settle=%dus drain=%dus warm-up=%" PRIu64
           " rounds (%.2f s) -> %" PRIu64 " WORK + %" PRIu64 " IDLE rounds, "
           "short=%" PRIu64 ", edge %.3f ms/round\n",
           bw_cw_phase_name(c->cold_phase), c->cold_settle_us, c->cold_drain_us,
           hres->cold_warmup_rounds, hres->cold_warmup_s, hres->rounds,
           hres->idle_rounds, hres->cold_short_rounds,
           hres->rounds ? hres->cold_edge_s / (double)hres->rounds * 1e3 : 0.0);
    if (x.cw) {
        printf("  counters        : windows %" PRIu64 "/%" PRIu64 " (work/idle), "
               "ioctl_short=%" PRIu64 ", G1 %s\n",
               bw_cw_windows(x.cw, BW_CW_KIND_WORK),
               bw_cw_windows(x.cw, BW_CW_KIND_IDLE), bw_cw_ioctl_short(x.cw),
               bw_cw_g1_ok(x.cw, 0.99) ? "ok" : "FAIL");
        const double ops = (double)(hres->bytes_done / BW_LINE);
        for (int p = 0; p < BW_CW_NPMU; p++)
            for (int e = 0; e < bw_cw_nevt(p); e++) {
                double wr = (double)bw_cw_sum_raw(x.cw, BW_CW_KIND_WORK, p, e);
                double ir = (double)bw_cw_sum_raw(x.cw, BW_CW_KIND_IDLE, p, e);
                double ws = bw_cw_mean_window_s(x.cw, BW_CW_KIND_WORK, p, e);
                double is = bw_cw_mean_window_s(x.cw, BW_CW_KIND_IDLE, p, e);
                double net = is > 0.0 ? wr - ir * ws / is : wr;
                printf("    %-22s work=%.0f idle=%.0f net/read_op=%.4f "
                       "(window %.3f s)\n", bw_cw_event_name(p, e), wr, ir,
                       ops > 0 ? net / ops : 0.0, ws);
            }
    }
    bw_cw_close(x.cw);
    free(x.rec);
    return rc;
}

int main(int argc, char **argv)
{
    cfg_t c;
    if (parse_args(argc, argv, &c) != 0) { usage(argv[0]); return BW_EXIT_USAGE; }

    /* HDM node discovery is a sysfs read, so it is safe under --dry-run. */
    if (c.is_hdm) {
        int node = -1;
        if (hdm_discover(&node) != 0) {
            if (!c.dry_run) {
                fprintf(stderr, "[hdm] no CXL HDM NUMA node found\n");
                return BW_EXIT_HW;
            }
            fprintf(stderr, "[hdm] node unresolved (dry-run continues)\n");
        }
        c.target_node = node;
    }

    char topo[64], casename[256];
    make_topology(&c, topo, sizeof(topo));
    make_case(&c, casename, sizeof(casename));

    printf("=== bw_run ===\n");
    printf("  case          : %s\n", casename);
    printf("  topology      : %s   (actor=%s dir=%s hint=%s)\n", topo,
           c.actor == ACT_DEVICE ? "device" : "host",
           c.dir == DIR_RD ? "rd" : "wr", c.hint_name);
    printf("  target        : %s -> numa node %d%s\n", c.target, c.target_node,
           c.is_hdm ? " (CPU-less HDM)" : "");
    printf("  working set   : %" PRIu64 " B (%" PRIu64 " lines), hugepage %s\n",
           c.ws_bytes, c.ws_bytes / BW_LINE, hp_str(c.hp_bytes));
    printf("  setup         : %s\n", c.setup);
    char cond_buf[32];
    snprintf(cond_buf, sizeof(cond_buf), "cpu%d", c.cond_cpu);
    {
        uint64_t win = c.window_bytes ? c.window_bytes : c.ws_bytes;
        uint64_t placed = 0;
        int      hold_cpus = 0;
        if (bw_setup_placed_preview(c.setup, win, c.src_cap,
                                    &placed, &hold_cpus) == 0)
            printf("  source        : %d holder core(s), placing %" PRIu64
                   " of %" PRIu64 " B (%.1f %%)%s\n",
                   hold_cpus, placed, win, 100.0 * (double)placed / (double)win,
                   placed < win ? " — the rest is CLFLUSHed to I" : "");
    }
    if (c.window_bytes)
        printf("  window        : %" PRIu64 " B (%" PRIu64 " lines) revisited "
               "each pass\n", c.window_bytes, c.window_bytes / BW_LINE);
    if (c.actor == ACT_DEVICE) {
        printf("  device        : loops=%d max_times=%u ports=%d chain=%s mode=%s\n",
               c.loops, c.max_times, c.ports,
               c.chain == BW_CHAIN_QUEUED ? "queued" : "safe",
               c.serialize ? "SERIALIZE (per-op latency, not bandwidth)" : "open-loop");
        printf("  window        : max_outstanding=%u (%s)\n", c.max_outstanding,
               c.max_outstanding ? "GLOBAL cap over both engines, needs the "
                                   "limiter bitstream"
                                 : "limiter bypassed -- open loop");
        if (c.dir == DIR_WR || c.p0_dir == DIR_WR) {
            uint64_t w = tgen_wstrb_resolve(c.wstrb);
            const char *m = tgen_wstrb_name(c.wstrb);
            printf("  wstrb         : mask_id=%s 0x%016llx write_bytes=%u -> %s\n",
                   m ? m : "custom", (unsigned long long)w,
                   tgen_wstrb_bytes(c.wstrb),
                   w == TGEN_WSTRB_FULL
                     ? "FULL LINE: WOWrInvF (nc) / ItoMWr (nc_push), the "
                       "historical opcodes"
                     : "PARTIAL: WOWrInv (nc) / WrInv (nc_push). A DIFFERENT "
                       "protocol flow, not the same one with fewer bytes -- "
                       "needs a bitstream with TGEN_PW_ID");
        }
        if (c.ports == 2 && c.p0_dir < 0)
            printf("  ports         : TWO AXI request ports, each task split "
                   "even/odd (stride 128 per port). The generator ceiling is "
                   "~800 Mops/s here vs ~398 on one port — read the per-port "
                   "bstat_ar_stall before the rate.\n");
        if (c.p0_dir >= 0)
            printf("  ports         : TWO AXI request ports, MIXED DIRECTION — "
                   "port 1 %s the LOWER half of the window, port 0 %s the "
                   "UPPER half (contiguous halves, stride 64, disjoint). The "
                   "batch retires only when BOTH engines finish, so a port "
                   "that ends early idles: read a low per-port rate together "
                   "with its stall_frac before calling it interference.\n",
                   c.dir == DIR_WR ? "writes" : "reads",
                   c.p0_dir == DIR_WR ? "writes" : "reads");
        if (c.device_bias)
            printf("  bias          : DEVICE BIAS requested (a{r,w}user[4]) — armed "
                   "only after the HDM PA proof; post-run DCOH flush is mandatory\n");
    }
    else if (c.repeat_setup > 0)
        printf("  host          : threads=%d nt=%d op_socket=%d WARM-PASS "
               "(%d x [re-establish the holder, ONE timed pass]), warmup=%d ms, "
               "conductor=%s\n",
               c.threads, c.use_nt, c.op_socket, c.repeat_setup,
               c.repeat_warmup_ms,
               c.cond_cpu ? cond_buf : "auto");
    else if (c.cold_pass)
        printf("  host          : threads=%d duration=%dms nt=%d op_socket=%d "
               "COLD-PASS (flush + one timed pass per round)\n",
               c.threads, c.duration_ms, c.use_nt, c.op_socket);
    else
        printf("  host          : threads=%d duration=%dms nt=%d op_socket=%d%s\n",
               c.threads, c.duration_ms, c.use_nt, c.op_socket,
               c.share_window ? " SHARE-WINDOW (every thread walks the whole "
                                "window from its own rotation)" : "");
    printf("  instruments   : trace=%zu axi=%d pmon_group=%d imc=%d\n",
           c.trace_window, c.axi_sample, c.pmon_group, c.imc);
    if (c.core_pmon)
        printf("  core counters : set=%s\n",
               c.core_set == BW_CORE_SET_PEND      ? "pend" :
               c.core_set == BW_VCORE_SET_OFFCORE  ? "offcore" :
               c.core_set == BW_VCORE_SET_WALK     ? "walk" :
               c.core_set == BW_VCORE_SET_CLEARS   ? "clears" :
               c.core_set == BW_VCORE_SET_LEVELS   ? "levels" :
               c.core_set == BW_VCORE_SET_XSNP     ? "xsnp" : "remote");
    printf("  csv           : %s\n", c.csv ? c.csv : "(none)");

    if (c.dry_run) { printf("  [dry-run] no hardware touched\n"); return BW_EXIT_OK; }

    /* Holder and worker threads pin cpufreq to keep the P-state up. Without a
     * restore, a sweep of dozens of cells leaves every holder core (36-43 and
     * 4-11) with scaling_min_freq nailed to maximum after the process exits —
     * machine-wide state that outlives the experiment. freqpin_restore_all is
     * idempotent and a no-op when nothing was pinned.
     * Deliberately NOT wired to a signal handler: a handler that exits early
     * would skip the out: unwind and leave the traffic generator running,
     * which on this rig is a much worse outcome than a stuck frequency floor. */
    atexit(freqpin_restore_all);

    /* Clear any INHERITED global PMON freeze before opening a counter.
     * MSR 0x2ff0 survives a crashed or killed tool (the sweeper SIGKILLs a
     * timed-out cell), and while it is set every iMC CAS read returns an
     * unchanging value. That surfaces as cas/op = 0.0000 with no imc_err —
     * which is exactly the signature of a pure device-cache hit, so a frozen
     * box would silently manufacture the most interesting possible result. */
    if (c.imc || c.imc_queue || c.pmon_group != BW_PMON_NONE)
        pmon_unfreeze_global();

    int rc = BW_EXIT_OK;
    tgen_handle_t h;
    int tgen_opened = 0;
    /* Declared up here with the other unwind-visible state: the out: label
     * calls post_run_dev_flush() as its catch-all, so this cannot live further
     * down where a `goto out` would jump over its initialiser. */
    dev_flush_t dflush;
    memset(&dflush, 0, sizeof(dflush));
    /* the host-memory twin (ds §10): allocating hints leave lines in the DCOH
     * host cache, and both cleanup paths must flush them out. */
    host_flush_t hflush;
    memset(&hflush, 0, sizeof(hflush));
    bw_buf_t *buf = NULL;
    bw_imc_t *imc = NULL;
    cha_mon_t *mon = NULL;   /* declared here: the cleanup path must see it */
    /* Holder cores stay alive for the WORK stream AND the matched IDLE window.
     * Keeping them through IDLE is deliberate: their keep-alive spin is
     * register-only, so it contributes identical (zero) memory traffic to both
     * windows and cancels exactly in NET = WORK - IDLE. */
    bw_holder_t *holder = NULL;
    bw_imc_res_t imc_w0, imc_w1, imc_i0, imc_i1;
    memset(&imc_w0, 0, sizeof(imc_w0)); memset(&imc_w1, 0, sizeof(imc_w1));
    memset(&imc_i0, 0, sizeof(imc_i0)); memset(&imc_i1, 0, sizeof(imc_i1));
    int imc_ok = 0, imc_idle_ok = 0;
    /* RPQ/WPQ queue counters and the worker-core pending counters — same
     * WORK/IDLE bracket discipline, independent of the CHA groups. */
    bw_imc_queue_t *imcq = NULL;
    bw_imc_queue_res_t imcq_w0, imcq_w1, imcq_i0, imcq_i1;
    memset(&imcq_w0, 0, sizeof(imcq_w0)); memset(&imcq_w1, 0, sizeof(imcq_w1));
    memset(&imcq_i0, 0, sizeof(imcq_i0)); memset(&imcq_i1, 0, sizeof(imcq_i1));
    int imcq_ok = 0, imcq_idle_ok = 0;
    bw_core_pend_t *corep = NULL;
    bw_core_pend_res_t corep_w0, corep_w1, corep_i0, corep_i1;
    memset(&corep_w0, 0, sizeof(corep_w0)); memset(&corep_w1, 0, sizeof(corep_w1));
    memset(&corep_i0, 0, sizeof(corep_i0)); memset(&corep_i1, 0, sizeof(corep_i1));
    int corep_ok = 0, corep_idle_ok = 0;
    /* Per-pass iMC accumulation, used only by --repeat-with-setup: see the
     * bracket comment in the repeat loop. imc_rep_n > 0 marks these as the
     * authoritative CAS figures for the row. */
    double imc_rep_rd = 0.0, imc_rep_wr = 0.0;
    int    imc_rep_n  = 0;
    /* --repeat-with-setup END-TO-END frame, device actor.
     *
     * dev.wall_ns is the SUM of the per-pass bw_dev_stream() walls, so it
     * excludes every rebuild that happens between them -- which is right for
     * the service rate and wrong for the delivered one. A corner whose holder
     * takes longer to rebuild the state than the device takes to read it has a
     * duty far below 1 and an end-to-end throughput far below its plateau, and
     * neither shows up in dev.wall_ns at all.
     *
     * So bracket the MEASURED rounds -- rebuild included, discard warm-up
     * excluded -- and report that beside the two existing frames rather than
     * folding it into either. rep_setup_s is the rebuild half of the same span,
     * so rep_wall_s - rep_setup_s is what the passes themselves cost including
     * the per-pass iMC reads. */
    double rep_wall_s = 0.0, rep_setup_s = 0.0;
    int    rep_wall_ok = 0;
    /* The host repeat mode's per-round context. Declared with the unwind-
     * visible state because a `goto out` must not jump over its initialiser. */
    host_round_ctx_t hround;
    memset(&hround, 0, sizeof(hround));

    /* ---- device handle ------------------------------------------------- */
    /* The host actor still wants the device for the cold / dcoh_warm setups
     * (they purge or warm the DCOH); host_dirty / host_shared are device-free,
     * so a missing BAR there degrades to a warning instead of a failed run. */
    int setup_needs_device = (!strcmp(c.setup, "cold") ||
                              !strcmp(c.setup, "cold_hdm") ||
                              !strncmp(c.setup, "dcoh_warm", 9));
    if (c.actor == ACT_DEVICE || setup_needs_device) {
        if (check_pcie_command(c.bdf) != 0 || avmm_check_version(c.bdf) != 0 ||
            tgen_open(&h, c.bdf) != 0) {
            fprintf(stderr, "[fatal] FPGA BAR unavailable for %s\n", c.bdf);
            return BW_EXIT_HW;
        }
        tgen_opened = 1;
    }

    /* ---- buffer -------------------------------------------------------- */
    buf = bw_alloc((size_t)c.ws_bytes, c.target_node, c.hp_bytes);
    if (!buf) {
        fprintf(stderr, "[fatal] bw_alloc(%" PRIu64 " B, node %d) failed\n",
                c.ws_bytes, c.target_node);
        rc = BW_EXIT_HW;
        goto out;
    }
    bw_buf_describe(buf, casename);

    /* ---- THE target_hdm PROOF ------------------------------------------ */
    /* The hint bit is derived here, from where the buffer demonstrably IS,
     * and never from a CLI flag. Both directions are checked, because both
     * mistakes wedge the DCOH:
     *   device + hdm   : every chunk must be wholly INSIDE the HDM node.
     *   device + dram  : no chunk may overlap it (bw_alloc already verifies
     *                    the NUMA node per page, so this is belt-and-braces —
     *                    but it is the cheap half of a power-cycle bet).
     * "Cannot read the window" is treated as failure, never as no constraint. */
    if (c.actor == ACT_DEVICE) {
        int hdm_node = -1;
        if (c.is_hdm) {
            hdm_node = c.target_node;
            int in = bw_buf_pa_within_node(buf, hdm_node);
            if (in != 1) {
                fprintf(stderr,
                    "REFUSED: cannot prove the buffer is inside the HDM window "
                    "of node %d (%s).\n"
                    "  target_hdm would be a guess, and a wrong guess wedges the "
                    "DCOH MSHR until a power cycle.\n",
                    hdm_node, in < 0 ? "window unreadable" : "chunk outside/mixed");
                report_hdm_pa_mismatch(buf, hdm_node, /*want_inside=*/1);
                rc = BW_EXIT_HW;
                goto out;
            }
            c.target_hdm = 1;
            printf("  [hdm] all %d chunk(s) verified inside node %d — "
                   "target_hdm=1\n", buf->nchunks, hdm_node);
            /* DEVICE BIAS is derived HERE, from the same proof and nowhere
             * else. parse_args established that the operator asked for it and
             * that the request shape is legal; this line is the only place the
             * bit can actually become 1, and it is downstream of the PA
             * evidence — so there is no code path on which a typo arms
             * a{r,w}user[4] on a host-attached line. */
            if (c.device_bias) {
                c.d2h_bypass = 1;
                printf("  [bias] device bias armed on the same proof — "
                       "d2h_bypass=1 (a{r,w}user[4]); the cell will end with a "
                       "DCOH device-cache flush\n");
            }
        } else if (hdm_discover(&hdm_node) == 0 && hdm_node >= 0) {
            if (bw_buf_pa_outside_node(buf, hdm_node) != 1) {
                fprintf(stderr,
                    "REFUSED: a host-DRAM device stream whose buffer overlaps "
                    "the HDM window of node %d.\n"
                    "  target_hdm=0 would be wrong for those lines.\n", hdm_node);
                report_hdm_pa_mismatch(buf, hdm_node, /*want_inside=*/0);
                rc = BW_EXIT_HW;
                goto out;
            }
        }
    }

    /* THE DEVICE-BIAS GATE, post-proof. Every branch above that could set
     * target_hdm=1 also sets d2h_bypass, so reaching here with the flag typed
     * and the bit clear means the proof did not run or did not pass — which
     * today cannot happen (the failing branch goto's out). It is checked
     * anyway, and as a hard error, because the cost of the check is one
     * comparison and the cost of it being missing is a run that reports Device
     * Bias while issuing Host-Bias requests. This is the LAST point before
     * bw_setup_state(), which is the first thing in the cell to write a TGEN
     * register. */
    if (c.device_bias && !c.d2h_bypass) {
        fprintf(stderr,
            "REFUSED: --device-bias could not be armed — target_hdm was never "
            "proven for this buffer.\n"
            "  Bit 7 on a host-attached PA is meaningless, so this is an error "
            "rather than a silent downgrade to host bias.\n");
        report_hdm_pa_mismatch(buf, c.target_node, /*want_inside=*/1);
        rc = BW_EXIT_HW;
        goto out;
    }

    /* ---- coherence setup state ----------------------------------------- */
    if (bw_setup_state(tgen_opened ? &h : NULL, buf, c.setup, c.hint4,
                       c.window_bytes, c.src_cap, &holder) != 0) {
        fprintf(stderr, "[fatal] bw_setup_state(%s) failed\n", c.setup);
        rc = BW_EXIT_HW;
        goto out;
    }

    /* ---- iMC baseline (WORK window opens right after) ------------------- */
    if (c.imc) {
        /* HDM media is behind the device, not a host iMC; the device socket's
         * controllers are still the right box to watch for its host traffic. */
        int sock = (c.target_node == 0 || c.target_node == 1) ? c.target_node : 1;
        imc = bw_imc_open(sock);
        if (!imc)
            fprintf(stderr, "[warn] bw_imc_open(socket %d) failed — CAS not reported\n", sock);
    }
    if (c.imc_queue) {
        int sock = (c.target_node == 0 || c.target_node == 1) ? c.target_node : 1;
        imcq = bw_imc_queue_open(sock);
        if (!imcq)
            fprintf(stderr, "[warn] bw_imc_queue_open(socket %d) failed — RPQ/WPQ not reported\n", sock);
    }

    /* ---- run ------------------------------------------------------------ */
    bw_dev_res_t dev;   memset(&dev, 0, sizeof(dev));
    bw_host_res_t hres; memset(&hres, 0, sizeof(hres));
    bw_trace_t *trace = NULL;
    bw_axi_t   *axi   = NULL;
    bw_axi_res_t axi_res; memset(&axi_res, 0, sizeof(axi_res));
    int axi_ok = 0, trace_ok = 0;
    double p50 = 0, p95 = 0, p99 = 0;
    size_t pairs = 0;
    int stream_rc = 0;
    int cpus[BW_MAX_THREADS];
    int nthreads = 0;

    pmon_snap_t work_snap, idle_snap;
    memset(&work_snap, 0, sizeof(work_snap));
    memset(&idle_snap, 0, sizeof(idle_snap));
    /* Per-(socket, slot) net PMON counts, built beside the socket-summed CSV
     * slots. See the PMON NET block for why the split is not optional. */
    char   pmon_sock_notes[512];
    size_t npm_no = 0;
    pmon_sock_notes[0] = 0;

    /* Declared out here so the reporting below can ask the task generator what
     * it actually did, instead of re-deriving it. */
    bw_dev_cfg_t dcfg = {
        .hint4        = c.hint4,
        .is_write     = (c.dir == DIR_WR),
        .loops        = c.loops,
        .chain        = c.chain,
        .mode         = c.serialize ? TGEN_MODE_SERIALIZE : 0u,
        .max_outstanding = c.max_outstanding,
        .max_times    = c.max_times,
        .ports        = c.ports,
        .p0_own_dir   = (c.p0_dir >= 0),
        .p0_is_write  = (c.p0_dir == DIR_WR),
        .p0_hint4     = c.p0_hint4,
        .wstrb        = c.wstrb,
        .p0_wstrb     = c.p0_wstrb,
        .rate_mops    = c.rate_mops,
        .window_bytes = c.window_bytes,
        .target_hdm   = c.target_hdm,   /* proven above, never parsed */
        .d2h_bypass   = c.d2h_bypass,   /* same proof, never parsed   */
    };

    /* --core-pmon must attach to the worker CPUs BEFORE the WORK window opens.
     * The host branch below re-derives the identical list for the stream
     * itself (bw_host_default_cpus is deterministic), so this only reads it
     * early; it does not change which cores run the stream. */
    if (c.core_pmon) {
        if (c.ncpus > 0) {
            nthreads = c.ncpus;
            memcpy(cpus, c.cpus, sizeof(int) * (size_t)nthreads);
        } else {
            nthreads = bw_host_default_cpus(c.op_socket, c.threads, cpus);
            if (nthreads <= 0) {
                fprintf(stderr, "[fatal] no CPUs available on socket %d\n", c.op_socket);
                rc = BW_EXIT_HW;
                goto out;
            }
        }
        corep = (c.core_set == BW_CORE_SET_PEND)
              ? bw_core_pend_open(cpus, nthreads)
              : bw_core_pend_open_set(cpus, nthreads, c.core_set);
        if (!corep)
            fprintf(stderr, "[warn] bw_core_pend_open failed — core counters not reported\n");
    }

    if (c.pmon_group != BW_PMON_NONE) {
        printf("[pmon] group %d (%s) WORK window\n",
               c.pmon_group, BW_PMON_GROUP_NAMES[c.pmon_group]);
        mon = pmon_window_begin(c.pmon_group);
    }
    if (imc) imc_ok = (bw_imc_read(imc, &imc_w0) == 0);
    if (imcq) imcq_ok = (bw_imc_queue_read(imcq, &imcq_w0) == 0);
    if (corep) corep_ok = (bw_core_pend_read(corep, &corep_w0) == 0);

    if (c.actor == ACT_DEVICE) {
        if (c.trace_window > 0) {
            trace = bw_trace_start(&h, c.trace_window);
            if (!trace) fprintf(stderr, "[warn] bw_trace_start failed — no latency percentiles\n");
        } else if (c.axi_sample) {
            axi = bw_axi_start(&h, BW_AXI_PERIOD_US);
            if (!axi) fprintf(stderr, "[warn] bw_axi_start failed — no AXI duty\n");
        }

        if (c.repeat_setup > 0) {
            /* G3. A corner whose stream CONSUMES its source state (any
             * allocating read, every write) only presents that state on pass 1;
             * a normal run of thousands of passes therefore reports the steady
             * state, not the initial one. So: rebuild the state, measure ONE
             * pass, repeat, and sum the hardware-frame cycles and ops.
             *
             * Only the measured passes are accumulated — bw_dev_stream times
             * itself, so the rebuild time sits between the windows rather than
             * inside them, and duty stays meaningful. */
            bw_dev_cfg_t one = dcfg;
            one.loops = 1;
            /* Warm-up: run the same (re-establish, one pass) loop for
             * repeat_warmup_ms and throw it away. The holder ramps its own
             * core once at start, but the package serves the first ~2.5 s at
             * lower core/uncore clocks regardless, so a short repeat cell
             * otherwise measures the clock ramp, not the corner (a 400-rep
             * cell converges to the settled 376 Mops/s anchor; a 12-rep cell
             * from idle reads 343). Nothing here is accumulated or
             * iMC-bracketed. */
            int warmed = 0;
            if (c.repeat_warmup_ms > 0) {
                struct timespec w0, wn;
                clock_gettime(CLOCK_MONOTONIC, &w0);
                while (stream_rc == 0) {
                    clock_gettime(CLOCK_MONOTONIC, &wn);
                    double ms = (double)(wn.tv_sec - w0.tv_sec) * 1e3 +
                                (double)(wn.tv_nsec - w0.tv_nsec) / 1e6;
                    if (ms >= (double)c.repeat_warmup_ms)
                        break;
                    int rr = 0;
                    if (warmed)         /* first warm-up pass: setup is fresh */
                        rr = holder ? bw_holder_reestablish(holder)
                                    : bw_setup_state(tgen_opened ? &h : NULL,
                                                     buf, c.setup, c.hint4,
                                                     c.window_bytes, c.src_cap,
                                                     NULL);
                    if (rr != 0) {
                        fprintf(stderr, "[fatal] re-establish failed in warm-up\n");
                        stream_rc = -1;
                        break;
                    }
                    bw_dev_res_t wres;
                    memset(&wres, 0, sizeof(wres));
                    stream_rc = bw_dev_stream(&h, buf, &one, &wres);
                    if (wres.err) {
                        dev.err = wres.err;
                        stream_rc = stream_rc ? stream_rc : -1;
                    }
                    warmed++;
                }
            }
            /* The measured span opens HERE: after the discard warm-up, before
             * the first round's rebuild.  See rep_wall_s at its declaration. */
            struct timespec m0, m1;
            clock_gettime(CLOCK_MONOTONIC, &m0);
            for (int r = 0; r < c.repeat_setup && stream_rc == 0; r++) {
                /* Re-establish through whichever mechanism this setup uses.
                 * A holder setup reuses its LIVE threads (bw_holder_reestablish)
                 * so the multi-second frequency ramp is paid once, not R times.
                 * A device-side or flush setup (cold / dcoh_warm) has no holder,
                 * so it is rebuilt by re-running bw_setup_state; without this
                 * branch such a corner would silently skip re-establishment and
                 * report a steady-state number under an initial-state name.
                 * After a warm-up the state is consumed even at r == 0. */
                int rr = 0;
                struct timespec s0, s1;
                clock_gettime(CLOCK_MONOTONIC, &s0);
                if (r > 0 || warmed)
                    rr = holder ? bw_holder_reestablish(holder)
                                : bw_setup_state(tgen_opened ? &h : NULL, buf,
                                                 c.setup, c.hint4,
                                                 c.window_bytes, c.src_cap,
                                                 NULL);
                clock_gettime(CLOCK_MONOTONIC, &s1);
                rep_setup_s += (double)(s1.tv_sec - s0.tv_sec) +
                               (double)(s1.tv_nsec - s0.tv_nsec) / 1e9;
                if (rr != 0) {
                    fprintf(stderr, "[fatal] re-establish failed on repeat %d\n", r);
                    stream_rc = -1;
                    break;
                }
                bw_dev_res_t one_res;
                memset(&one_res, 0, sizeof(one_res));
                /* Bracket the iMC counters around THIS PASS ONLY.
                 * Re-establishing the state is real DRAM-touching work — the
                 * holder stores to every line of the window — and it happens
                 * between passes. A single bracket around the whole repeat loop
                 * would therefore charge R rounds of the holder's own writes to
                 * the device's CAS/op, which is precisely the location witness
                 * these corners exist to provide. Accumulating per-pass deltas
                 * keeps the witness measuring the device and nothing else. */
                bw_imc_res_t p0, p1;
                if (imc && imc_ok) imc_ok = (bw_imc_read(imc, &p0) == 0);
                stream_rc = bw_dev_stream(&h, buf, &one, &one_res);
                if (imc && imc_ok && (bw_imc_read(imc, &p1) == 0)) {
                    imc_rep_rd += (double)p1.cas_read  - (double)p0.cas_read;
                    imc_rep_wr += (double)p1.cas_write - (double)p0.cas_write;
                    imc_rep_n++;
                }
                dev.completed_ops += one_res.completed_ops;
                dev.issued_ops    += one_res.issued_ops;
                dev.fpga_cycles   += one_res.fpga_cycles;
                dev.wall_ns       += one_res.wall_ns;
                dev.ntasks        += one_res.ntasks;
                dev.cycles_ovfl   |= one_res.cycles_ovfl;
                if (one_res.err) dev.err = one_res.err;
                /* BSTAT is armed and shuttered INSIDE bw_dev_stream(), so each
                 * pass brings its own window and the row's witness is their
                 * union. Merge rather than overwrite: without this the notes
                 * carried the LAST pass's counters under the whole row's name,
                 * so ar_stall_frac described 1/R of the measurement and
                 * bstat_ok said only whether the final shutter landed. The
                 * validity flag is the AND -- one failed shutter makes the sum
                 * short by an unknown amount, which is not a measurement.
                 * tgen_bstat_accum() owns the per-counter rule (sum / max /
                 * OR); the fractions in bw_note_bstat() are derived from the
                 * merged counters, so they need no separate handling. */
                if (r == 0) dev.bstat_ok = 1;
                dev.bstat_ok &= one_res.bstat_ok;
                if (one_res.bstat_ok) tgen_bstat_accum(&dev.bstat, &one_res.bstat);
                /* The W-handshake witness, merged the same way (ds 2026-09-11
                 * §5). bw_dev_stream() reads pbeats as a DELTA over its own
                 * stream, so the row's count is the SUM over the measured
                 * passes and the capability flag is their AND. Before this the
                 * repeat mode left all three at zero: every holder row reported
                 * pw_ok=0 and no partial beats, so the mask gate had nothing
                 * to check. The witness is the last pass's -- each pass arms
                 * the same mask, and the per-port count is the strong check. */
                if (r == 0) dev.pw_ok = one_res.pw_ok;
                else        dev.pw_ok &= one_res.pw_ok;
                for (int p = 0; p < 2; p++) {
                    dev.pw_pbeats[p] += one_res.pw_pbeats[p];
                    dev.pw_witness[p] = one_res.pw_witness[p];
                }
            }
            clock_gettime(CLOCK_MONOTONIC, &m1);
            rep_wall_s = (double)(m1.tv_sec - m0.tv_sec) +
                         (double)(m1.tv_nsec - m0.tv_nsec) / 1e9;
            rep_wall_ok = 1;
        } else {
            stream_rc = bw_dev_stream(&h, buf, &dcfg, &dev);
        }

        if (trace) {
            trace_ok = (bw_trace_stop(trace, &p50, &p95, &p99, &pairs) == 0);
            if (!trace_ok) fprintf(stderr, "[warn] bw_trace_stop failed\n");
        }
        if (axi) {
            axi_ok = (bw_axi_stop(axi, &axi_res) == 0);
            if (!axi_ok) fprintf(stderr, "[warn] bw_axi_stop failed\n");
        }
    } else {
        if (c.ncpus > 0) {
            nthreads = c.ncpus;
            memcpy(cpus, c.cpus, sizeof(int) * (size_t)nthreads);
        } else {
            nthreads = bw_host_default_cpus(c.op_socket, c.threads, cpus);
            if (nthreads <= 0) {
                fprintf(stderr, "[fatal] no CPUs available on socket %d\n", c.op_socket);
                rc = BW_EXIT_HW;
                goto out;
            }
            if (nthreads < c.threads)
                fprintf(stderr, "[warn] socket %d has only %d physical cores; "
                                "running %d threads\n", c.op_socket, nthreads, nthreads);
        }
        hround.imc         = imc;
        hround.imc_ok      = imc_ok;
        hround.w0_imc      = &imc_w0;
        hround.w0_imc_ok   = &imc_ok;
        hround.imcq        = imcq;
        hround.w0_imcq     = &imcq_w0;
        hround.w0_imcq_ok  = &imcq_ok;
        hround.corep       = corep;
        hround.w0_corep    = &corep_w0;
        hround.w0_corep_ok = &corep_ok;

        /* The paired P2 control has no holder by definition.  Allocation and
         * page placement may nevertheless have left a line in this process's
         * cache, so invalidate once before workers or counter windows start.
         * NT stores do not allocate, which preserves I for all later rounds. */
        if (c.repeat_setup > 0 && !strcmp(c.setup, "none") && c.use_nt &&
            bw_host_invalidate(buf) != 0) {
            fprintf(stderr, "[fatal] Path2 host invalidation failed\n");
            rc = BW_EXIT_HW;
            goto out;
        }

        bw_host_cfg_t hcfg = {
            .nthreads    = nthreads,
            .cpus        = cpus,
            .is_write    = (c.dir == DIR_WR),
            .use_nt      = c.use_nt,
            .nt_fence_bytes = c.nt_fence_bytes,
            .nt_payload_bytes = c.nt_payload_bytes,
            .duration_ms = c.duration_ms,
            .cold_pass   = c.cold_pass,
            .cold_settle_us = c.cold_settle_us,
            .window_bytes = c.window_bytes,
            .share_window = c.share_window,
            .cond_cpu_want = c.cond_cpu,
            .ready_mark     = host_ready_mark,
            .ready_mark_ctx = &hround,
        };
        if (c.repeat_setup > 0) {
            /* The host twin of the device repeat mode. parse_args has already
             * proved this setup places through a holder, so a NULL one here is
             * a bug rather than a configuration to fall back from. */
            if (!holder && (strcmp(c.setup, "none") || !c.use_nt)) {
                fprintf(stderr, "[fatal] --repeat-with-setup --actor host: "
                        "setup %s produced no holder\n", c.setup);
                rc = BW_EXIT_HW;
                goto out;
            }
            hround.holder = holder;
            hround.invalidate_buf = c.repeat_invalidate ? buf : NULL;
            hcfg.warm_pass       = 1;
            hcfg.warm_rounds     = (uint64_t)c.repeat_setup;
            hcfg.round_setup     = host_round_setup;
            hcfg.round_setup_ctx = &hround;
            hcfg.round_mark      = host_round_mark;
            hcfg.round_mark_ctx  = &hround;

            /* The warm-up is its OWN discarded stream call, not warm_warmup_ms
             * inside the measured one, and the reason is the counters. The
             * core-PMON bracket is opened once around the whole call, so
             * warm-up passes -- real loads on the very cores it watches --
             * would be inside it while completed_ops counted only the measured
             * rounds; a first run read xsnp_fwd_per_op = 39.7 for a corner
             * whose ceiling is 1.0. The same applies to the matched IDLE
             * window, which has to equal the MEASURED wall and nothing else.
             *
             * The cost of a second call is one extra bw_pin_and_ramp per
             * worker, and it is cheap precisely because the warm-up just ran:
             * the cores are already at the top P-state, so the ramp exits
             * immediately, and it sits outside the timed and wall windows
             * either way. What must NOT be paid per ROUND is that same ramp,
             * which is why the round loop still lives inside bw_host_stream. */
            if (c.repeat_warmup_ms > 0) {
                bw_host_cfg_t wcfg = hcfg;
                wcfg.warm_warmup_ms = c.repeat_warmup_ms;
                wcfg.warm_rounds    = 1;
                wcfg.round_mark     = NULL;   /* nothing here is counted */
                bw_host_res_t wres;
                if (bw_host_stream(buf, &wcfg, &wres) != 0) {
                    fprintf(stderr, "[fatal] warm-up stream failed\n");
                    rc = BW_EXIT_HW;
                    goto out;
                }
                printf("[warmup] %d ms of discarded (re-establish, one pass) "
                       "rounds, %.1f us/pass\n", c.repeat_warmup_ms,
                       wres.rounds ? wres.seconds / (double)wres.rounds * 1e6
                                   : 0.0);
                /* No re-baseline needed here: the measured call's ready_mark
                 * re-zeros every counter after ITS workers have ramped, which
                 * is strictly later than this point. */
            }
        }
        stream_rc = (c.cold_phase >= 0)
                  ? cold_window_stream(&c, buf, cpus, nthreads, &hcfg, &hres,
                                       casename)
                  : bw_host_stream(buf, &hcfg, &hres);
        if (c.repeat_setup > 0) {
            /* Hand the per-pass iMC sums to the same accumulators the device
             * branch fills, so the notes and the imc_bracket=per_pass label
             * below are written once for both actors. */
            imc_rep_rd = hround.rep_rd;
            imc_rep_wr = hround.rep_wr;
            imc_rep_n  = hround.rep_n;
        }
    }

    if (imc && imc_ok) imc_ok = (bw_imc_read(imc, &imc_w1) == 0);
    if (imcq && imcq_ok) imcq_ok = (bw_imc_queue_read(imcq, &imcq_w1) == 0);
    if (corep && corep_ok) corep_ok = (bw_core_pend_read(corep, &corep_w1) == 0);

    /* WORK wall duration — the IDLE window must match it exactly, or the
     * ambient subtraction is scaled wrong. Under --cold-pass the rate's
     * denominator (hres.seconds) covers only the timed passes while the PMON
     * and iMC brackets ran over the flush phases too, so the WALL figure is
     * the one the IDLE window has to match. */
    double work_seconds = (c.actor == ACT_DEVICE) ? dev.wall_ns / 1e9
                                                  : hres.wall_seconds;

    if (mon) {
        pmon_window_end(mon, &work_snap);
        mon = NULL;
    }

    /* An IDLE window runs for the CHA groups AND for a bare --imc: a raw CAS
     * total over a busy window is meaningless against ambient DRAM traffic, and
     * imc_cas_rd/op is the mandatory location witness on every source cell, so
     * it has to be a NET figure like everything else.  The RPQ/WPQ and core
     * counters use the same discipline: without the IDLE twin they would carry
     * ambient queue activity as if it were the stream's.
     *
     * The window must MATCH the work duration exactly or the subtraction is
     * scaled wrong, so a run too short to measure ambient in gets no
     * subtraction at all rather than a mis-scaled one — imc_net says which. */
    int idle_short = (work_seconds < BW_IMC_IDLE_MIN_S);
    int want_idle  = (c.pmon_group != BW_PMON_NONE)
                  || (imc && imc_ok && !idle_short)
                  || (imcq && imcq_ok && !idle_short)
                  || (corep && corep_ok && !idle_short);
    if (imc && imc_ok && idle_short && c.pmon_group == BW_PMON_NONE)
        fprintf(stderr, "[warn] work window %.4f s < %.2f s: reporting RAW iMC CAS "
                "(no ambient subtraction; notes carry imc_net=0)\n",
                work_seconds, BW_IMC_IDLE_MIN_S);

    if (want_idle) {
        printf("[idle] matched window (%.3f s, buffer still allocated, no traffic)\n",
               work_seconds);
        if (c.pmon_group != BW_PMON_NONE) mon = pmon_window_begin(c.pmon_group);
        if (imc && imc_ok) imc_ok = (bw_imc_read(imc, &imc_i0) == 0);
        if (imcq && imcq_ok) imcq_ok = (bw_imc_queue_read(imcq, &imcq_i0) == 0);
        if (corep && corep_ok) corep_ok = (bw_core_pend_read(corep, &corep_i0) == 0);
        sleep_seconds(work_seconds);
        if (imc && imc_ok) imc_ok = (bw_imc_read(imc, &imc_i1) == 0);
        if (imcq && imcq_ok) imcq_ok = (bw_imc_queue_read(imcq, &imcq_i1) == 0);
        if (corep && corep_ok) corep_ok = (bw_core_pend_read(corep, &corep_i1) == 0);
        if (mon) {
            pmon_window_end(mon, &idle_snap);
            mon = NULL;
        }
        imc_idle_ok   = (imc && imc_ok);
        imcq_idle_ok  = (imcq && imcq_ok);
        corep_idle_ok = (corep && corep_ok);
    }
    /* Clear the global freeze whenever a CHA group ran AT ALL, not merely when
     * the IDLE monitor started. The WORK window's cha_mon_stop() already SET
     * MSR 0x2ff0 on both sockets; if pmon_window_begin() then failed for the
     * IDLE window (calloc, MSR open, thread create), the old placement inside
     * `if (mon)` skipped the unfreeze and left the whole machine's uncore
     * frozen — silently zeroing every later perf-uncore read, including this
     * harness's own iMC CAS witness. */
    if (c.pmon_group != BW_PMON_NONE)
        pmon_unfreeze_global();

    if (stream_rc != 0) {
        fprintf(stderr, "[fatal] stream failed (rc=%d, err=%d)\n", stream_rc, dev.err);
        rc = BW_EXIT_HW;
        /* still emit the row: an err= note is evidence, a missing row is not */
    }

    /* The mandatory post-run DCOH device-cache flush, on the normal path.
     * HERE and not earlier: it is BAR MMIO, and both measurement windows (the
     * PMON WORK window and its matched IDLE twin) have to be closed first or
     * the flush's own traffic lands inside one of them. HERE and not only at
     * out:, so its verdict is still available when the notes are built a few
     * lines below — the out: call remains the catch-all for every path that
     * never reaches this point. See post_run_dev_flush(). */
    post_run_dev_flush(&h, tgen_opened, &c, &dflush);
    post_run_host_flush(&h, tgen_opened, &c, &hflush);

    /* ---- metrics -------------------------------------------------------- */
    bw_row_t row;
    memset(&row, 0, sizeof(row));
    row.case_name         = casename;
    row.topology          = topo;
    row.state_setup       = c.setup;
    /* The WORKING SET is what the device revisits, which is the window when one
     * is set — not the allocation, which is sized only to stay PA-contiguous.
     * With no window the two are equal, so existing rows are unaffected. */
    row.lines             = (c.actor == ACT_DEVICE)
                          ? bw_dev_pass_lines(buf, c.window_bytes)
                          : ((c.window_bytes && c.window_bytes < (uint64_t)buf->bytes)
                             ? c.window_bytes
                             : (uint64_t)buf->bytes) / BW_LINE;
    row.working_set_bytes = row.lines * BW_LINE;

    char hintcol[32];
    if (c.actor == ACT_DEVICE) snprintf(hintcol, sizeof(hintcol), "%s", c.hint_name);
    else snprintf(hintcol, sizeof(hintcol), "%s", c.use_nt ? "nt" : "temporal");
    row.hint = hintcol;

    double hw_seconds = 0, wall_seconds = 0, duty = 1.0, mops_wall = 0;

    if (c.actor == ACT_DEVICE) {
        /* HARDWARE frame: engine busy time from the FPGA's own 400 MHz cycle
         * counter. WALL frame: host monotonic clock, requeue gaps included. */
        hw_seconds   = (double)dev.fpga_cycles / (double)TGEN_TIMER_HZ;
        wall_seconds = dev.wall_ns / 1e9;
        duty         = (wall_seconds > 0.0) ? hw_seconds / wall_seconds : 0.0;

        row.have_times       = 1;
        row.times            = bw_dev_max_task(buf, &dcfg);
        row.seconds          = wall_seconds;
        row.have_issued      = 1;
        row.issued_ops       = dev.issued_ops;
        row.completed_ops    = dev.completed_ops;
        row.have_issue_mops  = (hw_seconds > 0.0);
        row.issue_mops       = (hw_seconds > 0.0) ? dev.issued_ops / hw_seconds / 1e6 : 0.0;
        row.complete_mops    = (hw_seconds > 0.0) ? dev.completed_ops / hw_seconds / 1e6 : 0.0;
        row.equiv_gibs       = (wall_seconds > 0.0)
                             ? (double)dev.completed_ops * BW_LINE / wall_seconds / BW_GIB : 0.0;
        mops_wall            = (wall_seconds > 0.0) ? dev.completed_ops / wall_seconds / 1e6 : 0.0;

        if (trace_ok) {
            row.have_lat = 1;
            row.p50_ns = p50; row.p95_ns = p95; row.p99_ns = p99;
        }
    } else {
        /* Host cores are the engine: no hardware/wall split, so duty is 1 by
         * construction and every rate uses the measured seconds. */
        uint64_t ops = hres.bytes_done / BW_LINE;
        wall_seconds = hres.seconds;
        hw_seconds   = hres.seconds;
        duty         = 1.0;

        row.seconds       = hres.seconds;
        row.completed_ops = ops;
        row.complete_mops = (hres.seconds > 0.0) ? (double)ops / hres.seconds / 1e6 : 0.0;
        row.equiv_gibs    = (hres.seconds > 0.0)
                          ? (double)ops * (c.nt_payload_bytes ? c.nt_payload_bytes : 64)
                            / hres.seconds / BW_GIB : 0.0;
        mops_wall         = row.complete_mops;
    }

    /* ---- PMON NET = WORK - IDLE ---------------------------------------- */
    if (work_snap.ok && idle_snap.ok) {
        double net[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS];
        int nsock = work_snap.nsock < idle_snap.nsock ? work_snap.nsock : idle_snap.nsock;
        if (nsock < 1) nsock = 1;
        for (int s = 0; s < CHA_MON_MAX_SOCKETS; s++)
            for (int e = 0; e < CHA_MON_MAX_EVENTS; e++)
                net[s][e] = (double)work_snap.v[s][e] - (double)idle_snap.v[s][e];
        bw_pmon_map(c.pmon_group, (const double (*)[CHA_MON_MAX_EVENTS])net,
                    nsock, &row.pmon);
        row.have_pmon = 1;
        /* THE PER-SOCKET SPLIT, kept because the CSV slots are socket TOTALS
         * and a total answers the wrong question on a cross-socket row. The
         * device is on socket 1; on a socket-0-homed row its request enters
         * socket 1's CHA on the PRQ queue and is forwarded to socket 0's home,
         * which sees it on RRQ instead. Summing the two sockets therefore adds
         * a requester-side queue to a home-side one and calls the result a
         * queue depth. Written as raw net counts, one key per (socket, slot),
         * so the reducer -- not this file -- decides which side a figure
         * means. */
        for (int s = 0; s < nsock && s < CHA_MON_MAX_SOCKETS; s++)
            for (int e = 0; e < CHA_MON_MAX_EVENTS; e++) {
                int n;
                if (net[s][e] == 0.0) continue;
                if (npm_no >= sizeof(pmon_sock_notes) - 1) break;
                n = snprintf(pmon_sock_notes + npm_no,
                             sizeof(pmon_sock_notes) - npm_no,
                             ";pmon_s%d_e%d=%.0f", s, e, net[s][e]);
                /* snprintf returns what it WOULD have written. Adding that
                 * unguarded lets npm_no pass the buffer size, after which
                 * `sizeof - npm_no` underflows to a huge size_t and the next
                 * call writes past the end. 2 sockets x 4 events cannot fill
                 * 512 bytes today, which is exactly why this would have sat
                 * here unnoticed until someone widened the event set. */
                if (n < 0) break;
                if ((size_t)n >= sizeof(pmon_sock_notes) - npm_no) {
                    npm_no = sizeof(pmon_sock_notes) - 1;
                    break;
                }
                npm_no += (size_t)n;
            }
    }

    /* ---- notes ---------------------------------------------------------- */
    /* Roomy on purpose: the per-slot PMON block below can add ~40 chars x 8
     * entries on top of the standard preamble, and nappend truncates silently. */
    /* 8 KiB, not 4: a --pmon-group row already emits 8 pm_* pairs, and the
     * per-port BSTAT witness adds ~14 more. nappend() truncates SILENTLY at
     * capacity, so the tail — which is where --tag and --note live, i.e. the
     * two fields a sweeper uses to identify the cell — would vanish with no
     * error. The size is the first defence; the explicit check below the
     * builder is the second. */
    char notes[8192];
    size_t no = 0;
    notes[0] = 0;
    nappend(notes, sizeof(notes), &no, "duty=%.4f", duty);
    nappend(notes, sizeof(notes), &no, ";mops_wall=%.4f", mops_wall);
    nappend(notes, sizeof(notes), &no, ";hw_s=%.6f;wall_s=%.6f", hw_seconds, wall_seconds);
    nappend(notes, sizeof(notes), &no, ";ntasks=%d",
            c.actor == ACT_DEVICE ? dev.ntasks : 0);
    nappend(notes, sizeof(notes), &no, ";chunks=%d;max_chunk=%zu",
            buf->nchunks, buf->max_chunk_bytes);
    nappend(notes, sizeof(notes), &no, ";hp=%s;hugetlb=%d",
            hp_str(buf->hp_bytes), buf->used_hugetlb);
    nappend(notes, sizeof(notes), &no, ";node=%d", buf->node);
    nappend(notes, sizeof(notes), &no, ";err=%d",
            c.actor == ACT_DEVICE ? dev.err : stream_rc);
    if (c.actor == ACT_DEVICE) {
        /* alloc_bytes != working_set_bytes only under --window-bytes; keeping
         * both makes a windowed row self-describing. */
        nappend(notes, sizeof(notes), &no, ";alloc_bytes=%zu;window_bytes=%" PRIu64,
                buf->bytes, c.window_bytes ? c.window_bytes : row.working_set_bytes);
        nappend(notes, sizeof(notes), &no,
                ";loops=%d;max_times=%u;ports=%d;chain=%s;mode=%s",
                c.repeat_setup > 0 ? 1 : c.loops, c.max_times, c.ports,
                c.chain == BW_CHAIN_QUEUED ? "queued" : "safe",
                c.serialize ? "serialize" : "openloop");
        nappend(notes, sizeof(notes), &no, ";max_outstanding=%u",
                c.max_outstanding);
        /* The split shape is a fact about the row, not a flag: an even/odd row
         * and a contiguous-halves row walk different lines on each port and
         * their per-port rates are not comparable. Emitted only when it is not
         * the default, so every historical parser keeps working. */
        if (c.p0_dir >= 0)
            nappend(notes, sizeof(notes), &no,
                    ";split=halves;p1_dir=%s;p0_dir=%s;p0_hint4=0x%x",
                    c.dir == DIR_WR ? "wr" : "rd",
                    c.p0_dir == DIR_WR ? "wr" : "rd",
                    (unsigned)c.p0_hint4);
        /* PARTIAL WRITE. Emitted on every device write row, full-line rows
         * included, because "this row was full-line" is a claim the results
         * doc has to be able to make from the CSV rather than from the absence
         * of a field.
         *
         * THREE THROUGHPUT NUMBERS, and they are not interchangeable:
         *   equiv_gibs / complete_mops   the existing columns; equiv_gibs
         *                                charges 64 B per op, which for a
         *                                partial write is a LINE-EQUIVALENT
         *                                figure and not bytes anyone updated.
         *   useful_gbs                   completed * write_bytes / active_s.
         *                                The bandwidth of bytes that actually
         *                                changed.
         *   line_equiv_gbs               completed * 64 / active_s, in SI GB/s,
         *                                so a partial row can be put beside a
         *                                full-line one on one axis while the
         *                                name says what it is.
         *
         * pw_pbeats is the delta across this stream and pw_witness is the last
         * strobe on the wire. A partial row is only a partial row if pbeats
         * equals the write ops that port completed — the witness alone would
         * say the LAST beat was masked, which is a weaker claim. */
        if (c.dir == DIR_WR || c.p0_dir == DIR_WR) {
            uint64_t w1 = tgen_wstrb_resolve(c.wstrb);
            const char *m1 = tgen_wstrb_name(c.wstrb);
            unsigned wb = tgen_wstrb_bytes(c.wstrb);
            nappend(notes, sizeof(notes), &no,
                    ";mask_id=%s;wstrb=0x%016llx;write_bytes=%u",
                    m1 ? m1 : "custom", (unsigned long long)w1, wb);
            if (c.p0_dir >= 0)
                nappend(notes, sizeof(notes), &no, ";p0_mask_id=%s",
                        tgen_wstrb_name(c.p0_wstrb)
                            ? tgen_wstrb_name(c.p0_wstrb) : "custom");
            if (hw_seconds > 0.0)
                nappend(notes, sizeof(notes), &no,
                        ";useful_gbs=%.4f;line_equiv_gbs=%.4f",
                        (double)dev.completed_ops * wb / hw_seconds / 1e9,
                        (double)dev.completed_ops * BW_LINE / hw_seconds / 1e9);
            nappend(notes, sizeof(notes), &no,
                    ";pw_ok=%d;pw_witness_p1=0x%016llx;pw_pbeats_p1=%llu"
                    ";pw_witness_p0=0x%016llx;pw_pbeats_p0=%llu",
                    dev.pw_ok,
                    (unsigned long long)dev.pw_witness[1],
                    (unsigned long long)dev.pw_pbeats[1],
                    (unsigned long long)dev.pw_witness[0],
                    (unsigned long long)dev.pw_pbeats[0]);
        }
        bw_note_bstat(notes, sizeof(notes), &no, &dev);
        if (c.repeat_setup > 0) {
            nappend(notes, sizeof(notes), &no,
                    ";repeat_with_setup=%d;state=initial", c.repeat_setup);
            if (c.repeat_warmup_ms > 0)
                nappend(notes, sizeof(notes), &no,
                        ";repeat_warmup_ms=%d", c.repeat_warmup_ms);
            /* THE END-TO-END FRAME, and the third rate this row carries.
             *  - complete_mops  hardware frame: engine busy time only.
             *  - mops_wall      sum of the per-pass stream walls: adds the
             *                   host's requeue gaps INSIDE a pass.
             *  - rep_wall_s     the measured rounds end to end: adds the
             *                   rebuild between passes, which is the state
             *                   this corner is named for and is not free.
             * rep_duty is the last two divided, so a corner whose holder costs
             * more than its read cannot publish a plateau without that fact
             * beside it. The discard warm-up is outside all three. */
            if (rep_wall_ok && rep_wall_s > 0.0)
                nappend(notes, sizeof(notes), &no,
                        ";rep_wall_s=%.6f;rep_setup_s=%.6f;rep_wall_mops=%.4f"
                        ";rep_wall_gbs=%.4f;rep_duty=%.4f",
                        rep_wall_s, rep_setup_s,
                        (double)dev.completed_ops / rep_wall_s / 1e6,
                        (double)dev.completed_ops * BW_LINE / rep_wall_s / 1e9,
                        wall_seconds / rep_wall_s);
        }
        else if (holder)
            nappend(notes, sizeof(notes), &no, ";state=steady");
        /* How much of the window the source structure actually holds. A capped
         * row is a KNOWN mixture of its named source and cold DRAM, and only
         * this pair of fields tells it apart from an uncapped row at the same
         * size — so it travels with the rate, not in the run log. */
        nappend(notes, sizeof(notes), &no, ";target_hdm=%d", c.target_hdm);
        /* THE RESOLVED bias, not the typed flag: d2h_bypass is what the
         * hardware was actually told, after the PA proof. It is written on
         * EVERY device row, not only the device-bias ones, so a Host-Bias
         * baseline row and a Device-Bias row are distinguishable from the CSV
         * alone — the whole point being that the two are indistinguishable in
         * the rate. `device_bias_req` appears only when the two disagree,
         * which is a state main() refuses to reach; if it ever shows up in a
         * CSV, that row is a bug report.
         *
         * This is the row's arming witness, NOT proof the mode engaged. The
         * only proof is the device's own trace beat (--trace-window; the bit
         * rides trace bit [60]). Never read a latency or rate delta as
         * evidence that bit 7 took effect. */
        nappend(notes, sizeof(notes), &no, ";d2h_bypass=%d", c.d2h_bypass);
        if (c.device_bias != c.d2h_bypass)
            nappend(notes, sizeof(notes), &no, ";device_bias_req=%d", c.device_bias);
        /* Whether the mandatory post-run DCOH flush actually ran, and what the
         * device said. A device-bias row whose flush failed is not just a bad
         * row — it is a warning about every LATER access to that HDM range,
         * so it has to be on the row rather than only in the run log. */
        nappend(notes, sizeof(notes), &no, ";dev_flush_post=%s",
                !dflush.done ? "skipped"
                             : (dflush.rc == 0 ? "ok" : "FAIL"));
        if (dflush.done && dflush.rc != 0)
            nappend(notes, sizeof(notes), &no, ";dev_flush_post_status=%s",
                    tgen_status_str(dflush.st));
        /* The same witness for the HOST-memory side (ds §10).  An allocating
         * hint -- shared / owned read, owned write -- leaves lines in the DCOH
         * host cache that outlive the window unless this ran. */
        nappend(notes, sizeof(notes), &no, ";host_flush_post=%s",
                !hflush.done ? "skipped"
                             : (hflush.rc == 0 ? "ok" : "FAIL"));
        if (hflush.done && hflush.rc != 0)
            nappend(notes, sizeof(notes), &no, ";host_flush_post_status=%s",
                    tgen_status_str(hflush.st));
        if (dev.cycles_ovfl)
            nappend(notes, sizeof(notes), &no, ";cycles_ovfl=1");
    } else {
        nappend(notes, sizeof(notes), &no, ";threads=%d;duration_ms=%d;nt=%d;op_socket=%d",
                nthreads, c.repeat_setup > 0 ? 0 : c.duration_ms,
                c.use_nt, c.op_socket);
        nappend(notes, sizeof(notes), &no, ";share_window=%d", c.share_window);
        if (c.repeat_setup > 0) {
            /* Same shape as the cold_pass block below and for the same reason:
             * hw_s/wall_s stay equal to the TIMED total, so duty is 1.0 and
             * every duty gate keeps its meaning, while the untimed half is
             * reported beside it rather than folded in. warm_setup_s is the
             * holder's rebuild time -- if it dwarfs the pass, the cell's wall
             * clock is the holder's, not the stream's. */
            double pass_us = hres.rounds
                           ? hres.seconds / (double)hres.rounds * 1e6 : 0.0;
            nappend(notes, sizeof(notes), &no,
                    ";warm_pass=1;repeat_rounds=%" PRIu64 ";pass_us=%.1f"
                    ";warm_read_s=%.6f;warm_setup_s=%.6f;warm_wall_s=%.6f"
                    ";warm_warmup_ms=%d;busy_mean_s=%.6f;busy_min_s=%.6f"
                    ";busy_max_s=%.6f;skew=%.4f;cond_cpu=%d;cond_cpu_want=%d",
                    hres.rounds, pass_us, hres.seconds, hres.flush_seconds,
                    hres.wall_seconds, c.repeat_warmup_ms, hres.busy_mean_s,
                    hres.busy_min_s, hres.busy_max_s,
                    hres.seconds > 0.0 ? hres.busy_mean_s / hres.seconds : 0.0,
                    hres.cond_cpu, c.cond_cpu);
            /* The END-TO-END frame: the measured rounds, rebuilds included,
             * discard warm-up excluded. warm_wall_s cannot be it -- it starts
             * before the warm-up, so on a 3 s warm-up in front of a 0.4 s
             * measurement it is 8x the span these ops belong to. Same three
             * rates as the device row: rep_wall_gbs is what the corner
             * DELIVERS end to end, complete_mops is what it serves while it is
             * reading, and rep_duty is the gap between them. */
            if (hres.meas_wall_seconds > 0.0)
                nappend(notes, sizeof(notes), &no,
                        ";rep_wall_s=%.6f;rep_setup_s=%.6f;rep_wall_gbs=%.4f"
                        ";rep_duty=%.4f",
                        hres.meas_wall_seconds, hres.flush_seconds,
                        (double)hres.bytes_done / hres.meas_wall_seconds / 1e9,
                        hres.seconds / hres.meas_wall_seconds);
        }
        if (c.cold_pass) {
            /* hw_s/wall_s above stay equal to the TIMED pass total, so duty
             * remains 1.0 and every existing duty gate keeps its meaning: the
             * cores really are 100 % busy inside the window the rate is
             * divided by. The flush phases are outside it, and they are
             * reported here rather than folded in, so a reader can see both
             * what was excluded and how long one pass was — the latter is the
             * barrier-overhead check (see bw_host.h). */
            double pass_us = hres.rounds
                           ? hres.seconds / (double)hres.rounds * 1e6 : 0.0;
            nappend(notes, sizeof(notes), &no,
                    ";cold_pass=1;cold_rounds=%" PRIu64 ";cold_pass_us=%.1f"
                    ";cold_read_s=%.6f;cold_flush_s=%.6f;cold_wall_s=%.6f"
                    ";cold_settle_us=%d;cold_busy_mean_s=%.6f"
                    ";cold_busy_min_s=%.6f;cold_busy_max_s=%.6f;cold_skew=%.4f"
                    ";cold_cond_cpu=%d;cond_cpu_want=%d;cold_wb_timed=%d",
                    hres.rounds, pass_us, hres.seconds, hres.flush_seconds,
                    hres.wall_seconds, c.cold_settle_us, hres.busy_mean_s,
                    hres.busy_min_s, hres.busy_max_s,
                    hres.seconds > 0.0 ? hres.busy_mean_s / hres.seconds : 0.0,
                    hres.cond_cpu, c.cond_cpu, (c.dir == DIR_WR) ? 1 : 0);
            /* The windowed loop's row. Its counts are NOT in this string --
             * they are per (pmu, box, event) in <cold_out>/summary.json, and
             * no imc_bracket key is written, so a phase row can never be read
             * as the old wall bracket. cold_flush_s above is then everything
             * untimed (flush + both tails + hooks) and cold_wall_s includes
             * the warm-up and the IDLE replay. */
            if (c.cold_phase >= 0)
                nappend(notes, sizeof(notes), &no,
                        ";cold_counter_phase=%s;cold_read_drain_us=%d"
                        ";cold_warmup_ms=%d;cold_warmup_rounds=%" PRIu64
                        ";cold_idle_rounds=%" PRIu64 ";cold_short_rounds=%" PRIu64
                        ";cold_edge_s=%.6f;cold_meas_wall_s=%.6f;cold_out=%s",
                        bw_cw_phase_name(c.cold_phase), c.cold_drain_us,
                        c.cold_warmup_ms, hres.cold_warmup_rounds,
                        hres.idle_rounds, hres.cold_short_rounds,
                        hres.cold_edge_s, hres.meas_wall_seconds,
                        c.cold_out ? c.cold_out : "");
        }
        nappend(notes, sizeof(notes), &no, ";cpus=");
        for (int i = 0; i < nthreads; i++)
            nappend(notes, sizeof(notes), &no, "%s%d", i ? "+" : "", cpus[i]);
        nappend(notes, sizeof(notes), &no, ";repeat_invalidate=%d", c.repeat_invalidate);
    }
    if (c.trace_window > 0) {
        nappend(notes, sizeof(notes), &no, ";trace_pairs=%zu", pairs);
        /* The ring holds 1024 beats and the pop path is ~4 MMIO ops per beat,
         * so a full-rate stream always outruns it: the percentiles describe a
         * SAMPLE of the run, not all of it. */
        if (!trace_ok) nappend(notes, sizeof(notes), &no, ";trace_err=1");
        else if (pairs < row.completed_ops)
            nappend(notes, sizeof(notes), &no, ";trace_truncated=1");
    }
    if (c.axi_sample) {
        if (axi_ok)
            nappend(notes, sizeof(notes), &no,
                    ";axi_samples=%" PRIu64 ";axi_ar_valid=%.4f;axi_ar_stall=%.4f"
                    ";axi_aw_valid=%.4f;axi_aw_stall=%.4f;axi_w_stall=%.4f;axi_r_valid=%.4f",
                    axi_res.nsamples, axi_res.ar_valid, axi_res.ar_stall,
                    axi_res.aw_valid, axi_res.aw_stall, axi_res.w_stall, axi_res.r_valid);
        else
            nappend(notes, sizeof(notes), &no, ";axi_err=1");
    }
    if (c.pmon_group != BW_PMON_NONE) {
        nappend(notes, sizeof(notes), &no, ";pmon_group=%s",
                BW_PMON_GROUP_NAMES[c.pmon_group]);
        if (!row.have_pmon) nappend(notes, sizeof(notes), &no, ";pmon_err=1");
        /* Every group's four RAW net slots, by event name and per-op.
         * The CSV can only name six figures, but several slots map to none of
         * them — TOR_INSERTS.IA_MISS, LLC_LOOKUP.LLC_ANY, OSB, HITME, and the
         * whole SRC group's location witnesses. Those are precisely the
         * counters that decide where a corner's data came from, so they go
         * here verbatim instead of being dropped. */
        if (work_snap.ok && idle_snap.ok) {
            int nsock = work_snap.nsock < idle_snap.nsock
                      ? work_snap.nsock : idle_snap.nsock;
            if (nsock < 1) nsock = 1;
            for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
                const char *nm = bw_pmon_slot_name(c.pmon_group, slot);
                if (!nm) continue;
                double v = 0.0, vi = 0.0;
                for (int s = 0; s < nsock; s++) {
                    v  += (double)work_snap.v[s][slot] - (double)idle_snap.v[s][slot];
                    vi += (double)idle_snap.v[s][slot];
                }
                nappend(notes, sizeof(notes), &no, ";pm_%s=%.0f", nm, v);
                if (row.completed_ops)
                    nappend(notes, sizeof(notes), &no, ";pm_%s_per_op=%.4f",
                            nm, v / (double)row.completed_ops);
                /* The IDLE arm's own raw count, both sockets summed.  A NET
                 * of ~0 cannot tell "this event never fires" from "it fires
                 * all the time and the stream added nothing"; only the idle
                 * arm can (llc_counter_smoke ds s5.3 G3 / s5.4 `dead`). */
                nappend(notes, sizeof(notes), &no, ";pm_%s_idle=%.0f", nm, vi);
            }
            /* The per-(socket, slot) split built during the NET pass. Emitted
             * as one blob so the slot loop above keeps its shape. */
            if (npm_no)
                nappend(notes, sizeof(notes), &no, "%s", pmon_sock_notes);
        }
    }
    if (imc && imc_ok) {
        /* Same WORK-IDLE subtraction as the CHA groups: an absolute CAS count
         * over a busy window is meaningless against ambient DRAM traffic. */
        double cas_rd, cas_wr;
        int    net;
        if (imc_rep_n > 0) {
            /* --repeat-with-setup: the sum of the per-pass brackets, which
             * excludes the between-pass state rebuild. No ambient subtraction —
             * the individual passes are far too short to measure ambient in,
             * and a mis-scaled subtraction is worse than none. */
            cas_rd = imc_rep_rd;
            cas_wr = imc_rep_wr;
            net    = 0;
            nappend(notes, sizeof(notes), &no, ";imc_bracket=per_pass;imc_passes=%d",
                    imc_rep_n);
        } else {
            cas_rd = (double)imc_w1.cas_read  - (double)imc_w0.cas_read;
            cas_wr = (double)imc_w1.cas_write - (double)imc_w0.cas_write;
            if (imc_idle_ok) {
                cas_rd -= (double)imc_i1.cas_read  - (double)imc_i0.cas_read;
                cas_wr -= (double)imc_i1.cas_write - (double)imc_i0.cas_write;
            }
            net = imc_idle_ok ? 1 : 0;
        }
        nappend(notes, sizeof(notes), &no,
                ";imc_cas_rd=%.0f;imc_cas_wr=%.0f;imc_ch=%d;imc_net=%d",
                cas_rd, cas_wr, imc_w1.nchannels, net);
        /* THE witness, per replan §2-P1: ~1.00 = every op reached DRAM,
         * ~0.002 = the data never left an on-chip cache. A bandwidth number
         * without this column is under-determined.
         *
         * UNDER --cold-pass IT IS NOT ATTRIBUTABLE, and saying so is the
         * point of imc_bracket. The counters bracket the WALL, which includes
         * every flush phase, while completed_ops counts only the timed
         * passes — and a flush phase is NOT quiet at the memory controller
         * (measured 256 MiB / 16 threads: ~0.7 read-CAS per flushed line
         * locally, plus ~1.5 write-CAS per line on a remote-homed row, the
         * in-memory directory being written back). The ratio therefore reads
         * ~1.7-1.9 on a pure read. Do not read that as over-fetch: bounding
         * the read phase by the DRAM rate the hot arm achieves puts the timed
         * phase at 1.00 CAS/op, with the remainder in the flush. */
        if (row.completed_ops)
            nappend(notes, sizeof(notes), &no, ";imc_cas_rd_per_op=%.4f",
                    cas_rd / (double)row.completed_ops);
        nappend(notes, sizeof(notes), &no, ";imc_bracket=%s",
                c.cold_pass ? "wall_incl_flush" : "work");
    } else if (c.imc) {
        nappend(notes, sizeof(notes), &no, ";imc_err=1");
    }
    if (imcq && imcq_ok) {
        /* RPQ/WPQ queue residency (plan section 3.2), WORK-IDLE net like the
         * CAS counters.  imc_rpq_cpi = occ/ins is the mean read-pending-queue
         * residency in iMC-clock cycles; imc_wpq_ins rides along to show the
         * write queue stayed ~0 on these read streams. */
        double rpqi = (double)imcq_w1.rpq_inserts   - (double)imcq_w0.rpq_inserts;
        double rpqo = (double)imcq_w1.rpq_occupancy - (double)imcq_w0.rpq_occupancy;
        double wpqi = (double)imcq_w1.wpq_inserts   - (double)imcq_w0.wpq_inserts;
        int net = 0;
        if (imcq_idle_ok) {
            rpqi -= (double)imcq_i1.rpq_inserts   - (double)imcq_i0.rpq_inserts;
            rpqo -= (double)imcq_i1.rpq_occupancy - (double)imcq_i0.rpq_occupancy;
            wpqi -= (double)imcq_i1.wpq_inserts   - (double)imcq_i0.wpq_inserts;
            net = 1;
        }
        nappend(notes, sizeof(notes), &no,
                ";imc_rpq_ins=%.0f;imc_rpq_occ=%.0f;imc_wpq_ins=%.0f"
                ";imc_rpq_ch=%d;imc_rpq_net=%d",
                rpqi, rpqo, wpqi, imcq_w1.nchannels, net);
        if (rpqi > 0)
            nappend(notes, sizeof(notes), &no, ";imc_rpq_cpi=%.2f", rpqo / rpqi);
    } else if (c.imc_queue) {
        nappend(notes, sizeof(notes), &no, ";imc_rpq_err=1");
    }
    if (corep && corep_ok) {
        /* Worker-core pending/backpressure (plan section 3.4), WORK-IDLE net,
         * normalized by the same cores' own busy cycles.  The idle cores halt,
         * so CPU_CLK_UNHALTED.THREAD nets out to the busy cycles of the work
         * window - no frequency assumption needed. */
        double p = (double)corep_w1.l1d_pending     - (double)corep_w0.l1d_pending;
        double o = (double)corep_w1.offc_outstanding - (double)corep_w0.offc_outstanding;
        double k = (double)corep_w1.core_clk        - (double)corep_w0.core_clk;
        double s = (double)corep_w1.stall_l3_miss   - (double)corep_w0.stall_l3_miss;
        int net = 0;
        if (corep_idle_ok) {
            p -= (double)corep_i1.l1d_pending      - (double)corep_i0.l1d_pending;
            o -= (double)corep_i1.offc_outstanding - (double)corep_i0.offc_outstanding;
            k -= (double)corep_i1.core_clk         - (double)corep_i0.core_clk;
            s -= (double)corep_i1.stall_l3_miss    - (double)corep_i0.stall_l3_miss;
            net = 1;
        }
        if (c.core_set == BW_VCORE_SET_LEVELS) {
            /* The four slots are MEM_LOAD_RETIRED L1_HIT / L2_HIT / L3_HIT /
             * L3_MISS, summed over the worker cores.  These are RETIRED LOADS,
             * not bytes: with a prefetcher-off sequential stream one retired
             * load is one line, but under any other setting the shares below
             * describe the load mix, NOT the byte mix.  Report the counts as
             * well as the shares so a reader can check that. */
            /* WORK-IDLE can push a component slightly negative when the
             * stream retires almost no loads at that level and the idle
             * window happened to retire a few.  A negative share reads as a
             * bug, so clamp and say that the clamp fired. */
            int clamped = 0;
            if (p < 0) { p = 0; clamped = 1; }
            if (o < 0) { o = 0; clamped = 1; }
            if (k < 0) { k = 0; clamped = 1; }
            if (s < 0) { s = 0; clamped = 1; }
            double tot = p + o + k + s;
            if (clamped)
                nappend(notes, sizeof(notes), &no, ";lvl_clamped=1");
            nappend(notes, sizeof(notes), &no,
                    ";core_set=levels;lvl_l1=%.0f;lvl_l2=%.0f;lvl_l3=%.0f"
                    ";lvl_l3miss=%.0f;core_ncpu=%d;core_net=%d",
                    p, o, k, s, corep_w1.ncpus, net);
            if (tot > 0)
                nappend(notes, sizeof(notes), &no,
                        ";lvl_l1_frac=%.4f;lvl_l2_frac=%.4f;lvl_l3_frac=%.4f"
                        ";lvl_l3miss_frac=%.4f;lvl_hit_frac=%.4f",
                        p / tot, o / tot, k / tot, s / tot, (p + o + k) / tot);
        } else if (c.core_set == BW_VCORE_SET_XSNP ||
                   c.core_set == BW_VCORE_SET_REMOTE) {
            /* WHERE the data came from, for a load that did NOT reach memory.
             *
             * XSNP is the ONLY witness that separates "another core on this
             * package forwarded it" from "the L3 had it".  MEM_LOAD_RETIRED
             * cannot: a cross-core snoop transfer is counted under neither
             * L3_HIT nor L3_MISS, so under `levels` it appears only as an
             * unexplained shortfall.  On an intra-socket cross-core corner
             * every issuer load should retire as XSNP_FWD, because the holder
             * holds M.  XSNP_NONE dominating means the line was in the LLC and
             * not in a core, and the cell is not the corner its name claims.
             *
             * REMOTE is the same question one socket further out.  0xd2 counts
             * only loads that stayed ON PACKAGE, so a line forwarded from the
             * far socket's core is an L3 MISS here and lands in NONE of the
             * XSNP slots -- that set would report "no forward" for a run that
             * is nothing but forwards.  0xd3 is the L3-miss data-source
             * breakdown and is where those loads actually land: REMOTE_HITM
             * (the far core held it dirty), REMOTE_FWD (forwarded clean), and
             * REMOTE_DRAM, the negative control that must stay small.
             *
             * Both sets are RETIRED LOADS on the ISSUER cores only, so unlike
             * the socket-wide iMC witness they cannot be polluted by another
             * tenant.  They CAN be diluted by the conductor spin under
             * warm_pass -- but only into L1_HIT, which neither set counts. */
            const int rem = (c.core_set == BW_VCORE_SET_REMOTE);
            if (p < 0) p = 0;
            if (o < 0) o = 0;
            if (k < 0) k = 0;
            if (s < 0) s = 0;
            nappend(notes, sizeof(notes), &no,
                    rem ? ";core_set=remote;rem_hitm=%.0f;rem_fwd=%.0f"
                          ";rem_dram=%.0f;l3_miss=%.0f;core_ncpu=%d;core_net=%d"
                        : ";core_set=xsnp;xsnp_fwd=%.0f;xsnp_no_fwd=%.0f"
                          ";xsnp_none=%.0f;l3_miss=%.0f;core_ncpu=%d;core_net=%d",
                    p, o, k, s, corep_w1.ncpus, net);
            /* Per OP, because that is how the figure and every gate read it:
             * "did the line come from a core" is a question about each load,
             * not about the run's totals. */
            if (row.completed_ops) {
                double ops = (double)row.completed_ops;
                nappend(notes, sizeof(notes), &no,
                        rem ? ";rem_hitm_per_op=%.4f;rem_fwd_per_op=%.4f"
                              ";rem_dram_per_op=%.4f;fwd_per_op=%.4f"
                            : ";xsnp_fwd_per_op=%.4f;xsnp_no_fwd_per_op=%.4f"
                              ";xsnp_none_per_op=%.4f;fwd_per_op=%.4f",
                        p / ops, o / ops, k / ops,
                        rem ? (p + o) / ops : p / ops);
            }
        } else {
            nappend(notes, sizeof(notes), &no,
                    ";core_l1d_pend=%.0f;core_offc_out=%.0f;core_clk=%.0f"
                    ";core_stall_l3m=%.0f;core_ncpu=%d;core_net=%d",
                    p, o, k, s, corep_w1.ncpus, net);
            if (c.core_set != BW_CORE_SET_PEND)
                nappend(notes, sizeof(notes), &no, ";core_set=%d", c.core_set);
            if (k > 0)
                nappend(notes, sizeof(notes), &no,
                        ";core_l1d_pend_avg=%.3f;core_offc_out_avg=%.3f"
                        ";core_stall_l3m_frac=%.4f",
                        p / k, o / k, s / k);
        }
    } else if (c.core_pmon) {
        nappend(notes, sizeof(notes), &no, ";core_pmon_err=1");
    }
    /* How much of the window the source structure actually holds. A capped row
     * is a KNOWN mixture of its named source and cold memory, and only this
     * pair of fields tells it apart from an uncapped row at the same size — so
     * it travels with the rate, not in the run log.
     *
     * BOTH ACTORS. It sat inside the device-only branch until 2026-09-08, so a
     * host --repeat-with-setup row -- which has exactly the same holder, the
     * same cap and the same failure mode -- carried no placement field at all
     * and its reader had to scrape the "placing N of M B" preamble out of the
     * log to check the corner was the corner. The fact is about the row, not
     * about who read it. */
    if (holder) {
        uint64_t win    = c.window_bytes ? c.window_bytes
                                         : (uint64_t)row.working_set_bytes;
        uint64_t placed = bw_holder_placed_bytes(holder);
        nappend(notes, sizeof(notes), &no,
                ";src_placed=%" PRIu64 ";src_placed_frac=%.4f",
                placed, win ? (double)placed / (double)win : 0.0);
        if (c.src_cap == BW_CAP_OFF)
            nappend(notes, sizeof(notes), &no, ";src_cap=off");
        else if (c.src_cap)
            nappend(notes, sizeof(notes), &no, ";src_cap=%" PRIu64, c.src_cap);
        else
            nappend(notes, sizeof(notes), &no, ";src_cap=auto");
    }
    if (c.rate_mops > 0.0)
        nappend(notes, sizeof(notes), &no, ";rate_cap_mops=%.3f", c.rate_mops);
    if (c.actor == ACT_HOST && c.use_nt)
        nappend(notes, sizeof(notes), &no, ";nt_fence_bytes=%" PRIu64,
                c.nt_fence_bytes ? c.nt_fence_bytes : UINT64_C(4096));
    if (c.actor == ACT_HOST && c.use_nt)
        nappend(notes, sizeof(notes), &no, ";nt_payload_bytes=%d;line_stride_bytes=64",
                c.nt_payload_bytes ? c.nt_payload_bytes : 64);
    if (c.tag)        nappend(notes, sizeof(notes), &no, ";tag=%s", c.tag);
    if (c.user_notes) nappend(notes, sizeof(notes), &no, ";note=%s", c.user_notes);
    /* nappend() saturates `no` at capacity rather than failing, so this is the
     * only place a truncated notes field can be noticed. Say so on stderr AND
     * in the field itself: a sweeper reads the CSV, a human reads the log, and
     * a silently half-written notes column is how a row loses the one key that
     * identified it. */
    if (no >= sizeof(notes)) {
        const char trunc[] = ";TRUNCATED=1";
        fprintf(stderr, "[warn] notes field hit its %zu-byte cap and was "
                        "truncated — this row's tail keys are missing\n",
                sizeof(notes));
        memcpy(notes + sizeof(notes) - sizeof(trunc), trunc, sizeof(trunc));
    }
    row.notes = notes;

    /* ---- report --------------------------------------------------------- */
    printf("\n--- result ---------------------------------------------------\n");
    printf("  case            : %s\n", row.case_name);
    printf("  topology        : %s  hint=%s setup=%s\n",
           row.topology, row.hint, row.state_setup);
    printf("  working set     : %" PRIu64 " B / %" PRIu64 " lines"
           " (%d chunk%s, %s pages, hugetlb=%d)\n",
           row.working_set_bytes, row.lines, buf->nchunks,
           buf->nchunks == 1 ? "" : "s", hp_str(buf->hp_bytes), buf->used_hugetlb);
    if (c.window_bytes) {
        printf("  window          : %" PRIu64 " B walked out of a %zu B allocation",
               c.window_bytes, buf->bytes);
        if (c.actor == ACT_DEVICE) printf(" (revisited %d times)", c.loops);
        printf("\n");
    }
    if (c.actor == ACT_DEVICE) {
        printf("  tasks           : %d (times/task=%" PRIu64 ", loops=%d)\n",
               dev.ntasks, row.times, c.loops);
        printf("  ops             : issued=%" PRIu64 " completed=%" PRIu64 " err=%d%s\n",
               dev.issued_ops, dev.completed_ops, dev.err,
               dev.cycles_ovfl ? "  [CYCLE COUNTER OVERFLOW — hw frame unreliable]" : "");
        printf("  hw frame        : %.6f s busy  -> %.3f Mops/s, issue %.3f Mops/s\n",
               hw_seconds, row.complete_mops, row.issue_mops);
        printf("  wall frame      : %.6f s total -> %.3f Mops/s, %.3f GiB/s  (duty %.3f)\n",
               wall_seconds, mops_wall, row.equiv_gibs, duty);
    } else {
        printf("  threads         : %d on socket %d%s\n",
               nthreads, c.op_socket, c.use_nt ? " (non-temporal stores)" : "");
        printf("  ops             : completed=%" PRIu64 " over %.6f s\n",
               row.completed_ops, row.seconds);
        printf("  rate            : %.3f Mops/s, %.3f GiB/s  (duty %.3f, single frame)\n",
               row.complete_mops, row.equiv_gibs, duty);
        const int lockstep = c.cold_pass || (c.repeat_setup > 0);
        if (lockstep)
            printf("  %s pass       : %" PRIu64 " rounds, %.1f us/pass timed; "
                   "%.3f s %s outside the window (wall %.3f s)%s\n",
                   c.cold_pass ? "cold" : "warm",
                   hres.rounds,
                   hres.rounds ? hres.seconds / (double)hres.rounds * 1e6 : 0.0,
                   hres.flush_seconds,
                   c.cold_pass ? "flushing" : "re-establishing",
                   hres.wall_seconds,
                   (hres.rounds && hres.seconds / (double)hres.rounds < 50e-6)
                       ? "  [pass < 50 us: barrier-bound, rate is a LOWER bound]" : "");
        if (lockstep && hres.cond_cpu < 0)
            printf("  conductor       : NO spare core — it shared a worker's core "
                   "for the whole run; this rate is a LOWER bound\n");
        if (lockstep && hres.seconds > 0.0)
            printf("  worker busy     : mean %.3f s (min %.3f, max %.3f) of the "
                   "%.3f s timed span -> skew %.3f%s\n",
                   hres.busy_mean_s, hres.busy_min_s, hres.busy_max_s,
                   hres.seconds, hres.busy_mean_s / hres.seconds,
                   hres.busy_mean_s / hres.seconds < 0.8
                       ? "  [workers idle waiting on the barrier: the thread "
                         "count, not the memory path, is pacing this cell]" : "");
    }
    if (row.have_lat)
        printf("  issue->complete : p50=%.1f ns p95=%.1f ns p99=%.1f ns  (%zu paired ops%s)\n",
               row.p50_ns, row.p95_ns, row.p99_ns, pairs,
               pairs < row.completed_ops ? ", SAMPLED" : "");
    if (c.axi_sample && axi_ok)
        printf("  axi duty        : ar_valid=%.3f ar_stall=%.3f aw_valid=%.3f "
               "aw_stall=%.3f w_stall=%.3f r_valid=%.3f (n=%" PRIu64 ")\n",
               axi_res.ar_valid, axi_res.ar_stall, axi_res.aw_valid,
               axi_res.aw_stall, axi_res.w_stall, axi_res.r_valid, axi_res.nsamples);
    if (row.have_pmon && row.pmon.valid) {
        printf("  pmon group      : %s  (NET = WORK - IDLE, both %.3f s)\n",
               BW_PMON_GROUP_NAMES[c.pmon_group], work_seconds);
        static const char *pn[6] = { "tor_inserts", "tor_occupancy", "sf_lookup",
                                     "dir_lookup", "snoops_sent", "snoop_resp_lnd" };
        const double pv[6] = { row.pmon.tor_inserts, row.pmon.tor_occupancy,
                               row.pmon.sf_lookup,   row.pmon.dir_lookup,
                               row.pmon.snoops_sent, row.pmon.snoop_resp_lnd };
        for (int i = 0; i < 6; i++) {
            if (pv[i] < 0.0) continue;   /* this group does not carry the slot */
            double per_op = row.completed_ops ? pv[i] / (double)row.completed_ops : 0.0;
            printf("    %-16s net=%14.0f  per_op=%8.4f\n", pn[i], pv[i], per_op);
        }
    }
    printf("  notes           : %s\n", row.notes);
    printf("--------------------------------------------------------------\n");

    if (c.csv) {
        if (csv_append(c.csv, &row) != 0 && rc == BW_EXIT_OK) rc = BW_EXIT_HW;
        else printf("[csv] appended to %s\n", c.csv);
    }

out:
    if (mon) { cha_mon_stop(mon); pmon_unfreeze_global(); }
    /* THE catch-all for the post-run device-cache flush: every `goto out`
     * above lands here, and a cell that failed is exactly the one most likely
     * to have left device-bias residue in the DCOH. A no-op if the normal path
     * already ran it. It must sit after the PMON teardown (MMIO inside a live
     * window is the same pollution --pmon-group refuses BAR instruments for),
     * before bw_free() (those pages must not go back to the kernel while the
     * device may still hold them) and before tgen_close() (it needs @h). */
    post_run_dev_flush(&h, tgen_opened, &c, &dflush);
    post_run_host_flush(&h, tgen_opened, &c, &hflush);
    /* Holder threads reference buf, so they must be joined BEFORE it is freed. */
    if (holder) bw_holder_stop(holder);
    if (imc) bw_imc_close(imc);
    if (imcq) bw_imc_queue_close(imcq);
    if (corep) bw_core_pend_close(corep);
    if (buf) bw_free(buf);
    if (tgen_opened) tgen_close(&h);
    return rc;
}
