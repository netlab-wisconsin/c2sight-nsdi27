/**
 * File: include/platform/plat_pmon_imc.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   PER-BOX uncore memory-side counters: the iMC channels (`uncore_imc_N`) and
 *   the mesh-to-memory boxes (`uncore_m2m_N`), read one box at a time.
 *
 *   WHY THIS EXISTS. src/bandwidth/bw_pmon.c has read these counters since the
 *   bandwidth harness was written, but it SUMS every box of a socket before the
 *   caller ever sees a number. A socket aggregate answers "how much DRAM
 *   traffic", and cannot answer "which memory controller did THIS cache line
 *   go to" -- the question doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md is
 *   built on. The aggregate is now a wrapper over this module (bw_imc_open()
 *   opens the same fds and sums them), so there is ONE perf_event_open box
 *   discovery in the tree instead of two that can drift.
 *
 *   THE PMU SHAPE. `uncore_imc_N` is one perf PMU TYPE per box index, shared by
 *   both packages; its cpumask lists one CPU per package, and the `cpu`
 *   argument of perf_event_open selects which package's box you get. So a
 *   socket's box list is "every uncore_imc_N whose cpumask contains a CPU of
 *   that package", and the box index N is the same on both sockets.
 *
 *   `imc_box` IS NOT `imc_id`. N is a Linux PMU label. Whether N means
 *   "controller N/2, channel N%2" is a MEASUREMENT (ds §4 Phase A,
 *   `box_map_gate`), not something to read off the enumeration order. This
 *   module deliberately exposes only the box index.
 *
 *   UMASK ENCODING. @umask is the PERF combined umask, exactly as `perf stat`
 *   spells it: bits [7:0] land in config[15:8] and bits [31:8] land in
 *   config[55:32] (see /sys/bus/event_source/devices/uncore_imc_0/format/umask
 *   = "config:8-15,32-55"). That is why M2M IMC_WRITES.ALL is written 0x1810
 *   here and as "umask 0x10 + xtra 0x18" in the PCICFG path of
 *   src/experiments/cacheline_latency/pmon_figs.c -- same bits, two spellings.
 *
 *   COUNTER BUDGET, AND THE HOLE IN IT. An SPR iMC box has 4 general counters.
 *   plat_imc_open() REFUSES nevts > PLAT_IMC_SLOTS rather than clamping -- but
 *   that cap is PER HANDLE, and it cannot see a SECOND handle opened on the
 *   same boxes. Two handles (a 2-event CAS pair plus the 4-event RPQ quad, say)
 *   put six events on four counters and the kernel rotates them.
 *
 *   Since 2026-09-02 every counter is opened with TOTAL_TIME_ENABLED /
 *   TOTAL_TIME_RUNNING and plat_imc_snap() SCALES a rotated count back up by
 *   enabled/running, the way perf itself does. plat_imc_mux_frac() reports the
 *   worst ratio the last snapshot saw: 1.0 means nothing rotated and the counts
 *   are exact; anything below it means they are ESTIMATES and a run quoting
 *   them must say so.
 *
 *   WHY THIS IS NOT A PRECAUTION. host_bw_lat_probe holds both handles. Before
 *   the fix its cas_rd/op read 0.665 on a stream where the same construction
 *   under bw_run (one handle) read 1.007, and the M2M IMC_READS twin inside the
 *   same probe read 1.007 -- 4/6 exactly, and nothing in the run said so. Every
 *   host_bw_lat / host_hdm_bw_lat run from 2026-08-18 (when the RPQ pair was
 *   added) to 2026-09-02 has iMC CAS and RPQ counts scaled by ~2/3. The RPQ
 *   RESIDENCY (occupancy/inserts) survives, because both halves rotate alike;
 *   the absolute CAS counts do not.
 *
 *   A FAILED fd IS NOT A ZERO. Per-box perf_event_open can fail for one box
 *   and succeed for its neighbours (a box the firmware hid, a permissions
 *   corner). A box whose event fd never opened reads back as `unavailable`,
 *   not 0 -- plat_imc_ok() reports it per (box, event) and
 *   plat_imc_unavailable() counts them, so a caller's topology gate can fail
 *   the run instead of publishing a dominant-box label chosen out of a vector
 *   with a hole in it.
 *
 *   GLOBAL FREEZE GOTCHA. MSR 0x2ff0 gates these boxes exactly like the CHA
 *   MSR counters. A tool that exits with the freeze set makes every later read
 *   here return 0. plat_preflight(.unfreeze_pmon = 1) clears it; do not open a
 *   plat_cha_t with the shutter CLOSED around a window you also want iMC
 *   counts for.
 */

#ifndef __PLAT_PMON_IMC_H__
#define __PLAT_PMON_IMC_H__

#include <stdint.h>

/* uncore_imc_0..15 / uncore_m2m_0..7 is more than any SPR part populates;
 * the open walk stops at the first missing index. */
#define PLAT_IMC_MAX_BOX  16
#define PLAT_IMC_SLOTS    4      /* general counters per box -- see above */

/* ---- encodings ----------------------------------------------------------
 * Every constant below is either lifted verbatim from a validated reader in
 * this repo or from include/platform/plat_msr.h. None are invented.
 *
 * CAS_COUNT (iMC event 0x05, SPR uncore guide Table 2-138): RD 0xcf = all
 * reads INCLUDING underfill (the read half of a partial-write RMW, e.g. an
 * ECC/directory update re-reading the line); WR 0xf0 = all writes. Both views
 * cover PCH0|PCH1. One 64 B demand read is ONE read CAS on its box. */
#define PLAT_IMC_EV_CAS            0x05
#define PLAT_IMC_UM_CAS_RD         0xcfu
#define PLAT_IMC_UM_CAS_WR         0xf0u

/* RPQ/WPQ, from bw_imc_queue_open(): RPQ_INSERTS and WPQ_INSERTS cover
 * PCH0|PCH1 in one umask; RPQ_OCCUPANCY does not and needs the two halves
 * summed. Occupancy is in uncore cycles. */
#define PLAT_IMC_EV_RPQ_INSERTS    0x10
#define PLAT_IMC_UM_RPQ_INSERTS    0x03u
#define PLAT_IMC_EV_RPQ_OCC_PCH0   0x80
#define PLAT_IMC_EV_RPQ_OCC_PCH1   0x81
#define PLAT_IMC_UM_RPQ_OCC        0x00u
#define PLAT_IMC_EV_WPQ_INSERTS    0x20
#define PLAT_IMC_UM_WPQ_INSERTS    0x03u

/* WPQ_OCCUPANCY is the WRITE twin of RPQ_OCCUPANCY and has the same shape: one
 * event per physical half-channel, NO unit-mask table, accumulating the queue
 * depth every uncore cycle. Read both and sum them, exactly as for RPQ.
 *
 * Verified against doc/manuals/uncore_performance_monitor_guide.pdf p.161
 * (WPQ_OCCUPANCY_PCH0 event 0x82 / WPQ_OCCUPANCY_PCH1 event 0x83, register
 * restrictions 0-3, no umask table) on 2026-09-01. GUESSING THE WRITE TWIN OF
 * A READ ENCODING IS HOW THIS TREE HAS BEEN WRONG BEFORE: the two are NOT
 * 0x80+2 by a rule, they happen to be adjacent, and the FULL-cycles pair below
 * is the counter-example -- PCH0 is 0x22 but PCH1 is 0x16, not 0x23.
 *
 * WHAT WPQ RESIDENCY MEANS, AND WHAT IT DOES NOT. The manual states plainly
 * (p.160, WPQ_CYCLES_NE) that a write "completes" from the rest of the
 * system's point of view as soon as it is POSTED to the iMC, so the average
 * WPQ latency "is actually not useful for deconstruction of intermediate write
 * latencies". Occupancy/inserts is therefore a measure of how deep the write
 * queue ran, NOT of how long a write took. Any caller quoting it must say so.
 */
#define PLAT_IMC_EV_WPQ_OCC_PCH0   0x82
#define PLAT_IMC_EV_WPQ_OCC_PCH1   0x83
#define PLAT_IMC_UM_WPQ_OCC        0x00u

/* Queue not-empty / full cycles, both halves in one umask for NE (Tables 2-163
 * and 2-177: PCH0 = 0x01, PCH1 = 0x02) and one event per half for FULL, whose
 * PCH1 code is 0x15 (RPQ) / 0x16 (WPQ) and NOT the next code after PCH0.
 * Verified on the same pages (RPQ p.151-152, WPQ p.159-160). A FULL count is
 * an admission signal: while the queue is full the home agent cannot issue any
 * further request of that direction into the controller. */
#define PLAT_IMC_EV_RPQ_CYCLES_NE     0x11
#define PLAT_IMC_EV_WPQ_CYCLES_NE     0x21
#define PLAT_IMC_UM_Q_CYCLES_NE       0x03u   /* PCH0 | PCH1                 */
#define PLAT_IMC_EV_RPQ_CYC_FULL_PCH0 0x12
#define PLAT_IMC_EV_RPQ_CYC_FULL_PCH1 0x15
#define PLAT_IMC_EV_WPQ_CYC_FULL_PCH0 0x22
#define PLAT_IMC_EV_WPQ_CYC_FULL_PCH1 0x16
#define PLAT_IMC_UM_Q_CYC_FULL        0x00u

/* M2M: the reads/writes the mesh side issues to the attached iMC. Calibrated
 * 2026-07-16 (log/events_verify/20260716_m2m_read_count/): the 4-box sum
 * equals iMC CAS.WR on a memset load. Perf spelling of the PCICFG pair in
 * src/experiments/cacheline_latency/pmon_figs.c. */
#define PLAT_M2M_EV_IMC_READS      0x24
#define PLAT_M2M_UM_IMC_READS_ALL  0x0304u   /* low 0x04 + ext 0x03 */
#define PLAT_M2M_EV_IMC_WRITES     0x25
#define PLAT_M2M_UM_IMC_WRITES_ALL 0x1810u   /* low 0x10 + ext 0x18 */

/* M2M in-memory directory, the pair host_bw_lat_probe's `dir` set has used
 * since before 2026-09-04 (uncore guide Tables 2-259 / 2-261). LOOKUP.ANY is
 * umask 0x01. UPDATE.ANY is the seven transition bits in umask[7:0] plus the
 * HIT|MISS pair in the extension, 0x037f combined -- "every update".
 * NOT the CHA's DIR_UPDATE.HA / .TOR: a different box and a different count,
 * and the two must never share a column name. */
#define PLAT_M2M_EV_DIR_LOOKUP        0x20
#define PLAT_M2M_UM_DIR_LOOKUP_ANY    0x0001u
#define PLAT_M2M_EV_DIR_UPDATE        0x21
#define PLAT_M2M_UM_DIR_UPDATE_ANY    0x037fu

/* ---- UPI link layer (uncore_upi_N) --------------------------------------
 * SAME PMU SHAPE, DIFFERENT BOX MEANING. `uncore_upi_N` is one perf PMU type
 * per LINK (this part has three), shared by both packages, and its cpumask
 * lists one CPU per package exactly like uncore_imc. So plat_upi_open() is
 * plat_imc_open_pmu("uncore_upi", ...) and nothing else -- N IS THE LINK
 * INDEX, NOT THE SOCKET. The socket comes from the @socket argument, which
 * picks which package's CPU perf_event_open is called on. Reading a
 * "direction" therefore means reading one socket's THREE Tx boxes, and the
 * peer socket's three Rx boxes are the cross-check, not the same number.
 *
 * ALL_DATA IS NOT A PACKET COUNT. A UPI flit packs up to three mesh packets
 * in three slots and TxL_FLITS.ALL_DATA (umask b00001111) opens all three
 * slot bits at once, so ONE data flit can add 0..3 to the counter (uncore
 * guide Table 2-230, and the note above Table 2-215). Callers must report the
 * raw event RATE and must not relabel it "flits/s" or "packets/s".
 *
 * Encodings verified against doc/manuals/uncore_performance_monitor_guide.pdf
 * pp.194-208 (Tables 2-215, 2-224 RxL_FLITS, 2-230 TxL_FLITS) on 2026-08-28.
 * TxL_INSERTS/TxL_OCCUPANCY have no unit-mask table -- umask 0. RxL_INSERTS
 * and RxL_OCCUPANCY are per-slot (Tables 2-225/2-226): use PLAT_UPI_UM_SLOTS. */
#define PLAT_UPI_BOXES               3       /* links per package on this part */
#define PLAT_UPI_EV_CLOCKTICKS       0x01
#define PLAT_UPI_EV_TXL_FLITS        0x02
#define PLAT_UPI_EV_RXL_FLITS        0x03
#define PLAT_UPI_UM_FLITS_ALL_DATA   0x0fu   /* b00001111 */
#define PLAT_UPI_UM_FLITS_NON_DATA   0x97u   /* b10010111 */
#define PLAT_UPI_UM_FLITS_ALL_NULL   0x27u   /* b00100111 */
#define PLAT_UPI_UM_SLOTS            0x07u   /* SLOT0|SLOT1|SLOT2            */
#define PLAT_UPI_EV_RXL_BUF_INSERTS  0x30
#define PLAT_UPI_EV_RXL_BUF_OCC      0x32
#define PLAT_UPI_EV_TXL_BUF_INSERTS  0x40
#define PLAT_UPI_EV_TXL_BUF_OCC      0x42
#define PLAT_UPI_EV_RXL0P_CYCLES     0x25
#define PLAT_UPI_EV_TXL0P_CYCLES     0x27

/* ---- M3UPI (uncore_m3upi_N) ---------------------------------------------
 * The mesh side of the UPI stack: M3UPI translates between mesh packets and
 * UPI flits, so a cross-socket request queues HERE before it ever reaches the
 * link layer above.  SAME PMU SHAPE AS uncore_upi -- N IS THE LINK INDEX, NOT
 * THE SOCKET, the cpumask lists one CPU per package, and plat_m3upi_open() is
 * plat_imc_open_pmu("uncore_m3upi", ...) and nothing else.
 *
 * THREE PROGRAMMING RESTRICTIONS, all from the uncore guide.  None of them
 * fails loudly: break one and the counter reads a plausible zero.
 *
 *  1. CMS AND NON-CMS EVENTS CANNOT SHARE AN INSTANCE.  Guide p292, section
 *     2.9.1 Note: "it is not possible to count CMS and non-CMS events at the
 *     same time within a M3UPI instance."  M3UPI is one of the three boxes
 *     that carry the shared mesh-stop event block (p38: "CHA, M2PCIe and M3
 *     Intel UPI"), so TxR_HORZ_* (0xA0/0xA1) can be programmed here -- but
 *     only in a handle that programs NOTHING ELSE.  Two passes, not one.
 *  2. THE FLOW-QUEUE OCCUPANCY EVENTS ARE COUNTER-0 ONLY.  Table 2-367 p293
 *     gives "Ctrs: 0" for TxC_AD_FLQ_OCCUPANCY (0x1C), TxC_BL_FLQ_OCCUPANCY
 *     (0x1D), TxC_AK_FLQ_OCCUPANCY (0x1E) and TxC_BL_WB_FLQ_OCCUPANCY (0x1F),
 *     and the inserts twins' definition adds "Only a single FlowQ queue can
 *     be tracked at any given time".  ONE flow-queue occupancy per handle.
 *     The INSERTS twins (0x2D/0x2E/0x2F) are unrestricted, 0-3.
 *  3. THE BL FLOW-QUEUE CLASS NAMES ARE NOT TRUSTWORTHY.  Table 2-407
 *     (TxC_BL_FLQ_INSERTS) and Table 2-408 (TxC_BL_FLQ_OCCUPANCY) assign
 *     DIFFERENT bits to the same class name, and 2-407's Extension column is
 *     rotated against its own Description column.  perf's SPR JSON transcribes
 *     2-407 verbatim, misalignment included, so `perf list` resolves nothing.
 *     A caller must decide which bit carries its traffic BY MEASUREMENT (an
 *     inserts-per-line identity), not by the name.  The AD twins (Tables
 *     2-403 / 2-404) are clean: VN0_REQ 0x01, VN0_SNP 0x02, VN0_RSP 0x04,
 *     VN0_WB 0x08, and there is no VN1_WB row.
 *
 * Encodings verified against the guide pp.292-318 on 2026-09-04. */
#define PLAT_M3UPI_EV_CLOCKTICKS        0x01  /* uclks in the M3 domain, p295 */
#define PLAT_M3UPI_EV_TXC_AD_FLQ_OCC    0x1C  /* ctr 0 ONLY                   */
#define PLAT_M3UPI_EV_TXC_BL_FLQ_OCC    0x1D  /* ctr 0 ONLY                   */
#define PLAT_M3UPI_EV_TXC_AD_FLQ_INS    0x2D
#define PLAT_M3UPI_EV_TXC_BL_FLQ_INS    0x2E
#define PLAT_M3UPI_EV_RXC_INSERTS_VN0   0x41  /* VN0 ingress (from CMS)       */
#define PLAT_M3UPI_EV_RXC_OCCUPANCY_VN0 0x45  /* same umask table as 0x41     */
/* Tables 2-392 / 2-394 (RxC_*_VN0), consistent with each other and internally
 * consistent -- unlike the BL flow-queue pair above. */
#define PLAT_M3UPI_UM_RXC_AD_REQ        0x01u
#define PLAT_M3UPI_UM_RXC_AD_SNP        0x02u
#define PLAT_M3UPI_UM_RXC_AD_RSP        0x04u
#define PLAT_M3UPI_UM_RXC_BL_RSP        0x08u
#define PLAT_M3UPI_UM_RXC_BL_WB         0x10u
#define PLAT_M3UPI_UM_RXC_BL_NCB        0x20u
#define PLAT_M3UPI_UM_RXC_BL_NCS        0x40u
/* Tables 2-403 / 2-404, the AD flow queue: names and descriptions agree. */
#define PLAT_M3UPI_UM_AD_FLQ_VN0_REQ    0x01u
#define PLAT_M3UPI_UM_AD_FLQ_VN0_RSP    0x04u
/* Tables 2-407 / 2-408, the BL flow queue: THE BIT, NOT THE CLASS.  These are
 * named by their position, deliberately, because which class each carries is
 * what restriction 3 above says must be measured.  The OCCUPANCY table's own
 * Description column (and Table 2-405's, its neighbour) reads bit 0 = RSP,
 * bit 1 = WB, bit 2 = NCB, bit 3 = NCS; the INSERTS table's Extension column
 * disagrees.  Do not put a class name on these in a caller's CSV without an
 * identity gate behind it. */
#define PLAT_M3UPI_UM_BL_FLQ_VN0_B0     0x01u
#define PLAT_M3UPI_UM_BL_FLQ_VN0_B1     0x02u
#define PLAT_M3UPI_UM_BL_FLQ_VN0_B2     0x04u
#define PLAT_M3UPI_UM_BL_FLQ_VN0_B3     0x08u

/* One counter slot's programming. @name is carried for the caller's own
 * reporting; this module only stores it. */
typedef struct {
    const char *name;
    uint8_t     event;
    uint32_t    umask;      /* PERF combined umask -- see the header comment */
} plat_imc_evt_t;

/* Raw cumulative read-back. Rows are the handle's box slots (0..nbox-1), NOT
 * the uncore_imc_N index -- map with plat_imc_box_id(). A (box, event) whose
 * fd never opened reads 0 here and 0 from plat_imc_ok(). */
typedef struct {
    int      nbox;
    uint64_t c[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
} plat_imc_snap_t;

/* Difference of two snapshots. Signed so a caller can subtract a matched IDLE
 * window from a WORK window without a second type; the values plat_imc_delta()
 * itself produces are never negative. */
typedef struct {
    int      nbox;
    int64_t  d[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
} plat_imc_delta_t;

typedef struct plat_imc plat_imc_t;

/**
 * plat_imc_open_pmu - open @nevts counters on every @pmu box of @socket.
 *
 * @pmu:    PMU name prefix WITHOUT the index, e.g. "uncore_imc" or
 *          "uncore_m2m". The walk tries <pmu>_0, <pmu>_1, ... and stops at the
 *          first index with no sysfs `type` file.
 * @socket: physical package id. A box is taken only when its cpumask contains
 *          a CPU of that package.
 * @evts:   event table, slot e = evts[e].
 * @nevts:  1..PLAT_IMC_SLOTS. More is REFUSED (see the counter-budget note).
 *
 * Returns NULL when no box opened at all -- which is what "the perf uncore
 * path is unavailable" looks like (no CAP_PERFMON, perf_event_paranoid, or the
 * PMU is not there). A partial open SUCCEEDS and is reported by
 * plat_imc_unavailable(): silently dropping a box would corrupt exactly the
 * per-box vector this module exists to produce.
 */
plat_imc_t *plat_imc_open_pmu(const char *pmu, int socket,
                              const plat_imc_evt_t *evts, int nevts);

/* plat_imc_open_pmu("uncore_imc", ...) / ("uncore_m2m", ...). */
plat_imc_t *plat_imc_open(int socket, const plat_imc_evt_t *evts, int nevts);
plat_imc_t *plat_m2m_open(int socket, const plat_imc_evt_t *evts, int nevts);

/* plat_imc_open_pmu("uncore_upi", ...). Nothing more: the discovery, the
 * cpumask -> package rule and the partial-open policy are identical. */
plat_imc_t *plat_upi_open(int socket, const plat_imc_evt_t *evts, int nevts);

/* plat_imc_open_pmu("uncore_m3upi", ...). Same shape again -- N is the LINK.
 * READ THE THREE RESTRICTIONS above PLAT_M3UPI_EV_* before choosing @evts:
 * one flow-queue occupancy per handle, CMS and non-CMS events never in the
 * same handle, and the BL flow-queue class names are unreliable. */
plat_imc_t *plat_m3upi_open(int socket, const plat_imc_evt_t *evts, int nevts);

int plat_imc_nbox(const plat_imc_t *m);          /* boxes held, 0 on NULL     */
int plat_imc_nevt(const plat_imc_t *m);          /* events programmed         */
int plat_imc_socket(const plat_imc_t *m);        /* the package, -1 on NULL   */
int plat_imc_box_id(const plat_imc_t *m, int b); /* uncore_<pmu>_N index      */
int plat_imc_box_cpu(const plat_imc_t *m, int b);/* cpumask CPU used to open  */
const char *plat_imc_pmu(const plat_imc_t *m);   /* the PMU name prefix       */

/* 1 when (box slot @b, event @e) has a live fd, 0 when that counter is
 * UNAVAILABLE. Never confuse the second with a measured zero. */
int plat_imc_ok(const plat_imc_t *m, int b, int e);

/* Worst time_running/time_enabled ratio seen by the LAST plat_imc_snap().
 * 1.0 = no multiplexing, the counts are exact. Below 1.0 the counts were
 * scaled back up and are estimates -- see the counter-budget note. 1.0 before
 * the first snapshot, and on NULL. */
double plat_imc_mux_frac(const plat_imc_t *m);

/* How many (box, event) pairs failed to open. 0 is the only value a topology
 * gate should accept. */
int plat_imc_unavailable(const plat_imc_t *m);

/* Read every live counter into @out. Returns 0, or -1 on a bad argument. A
 * dead counter leaves its cell 0. */
int plat_imc_snap(plat_imc_t *m, plat_imc_snap_t *out);

/* @out = @b - @a, per box per event. Counters are free-running and monotonic,
 * so a negative difference means the snapshots were swapped: it is clamped to
 * 0 rather than propagated. PURE. */
void plat_imc_delta(const plat_imc_snap_t *a, const plat_imc_snap_t *b,
                    plat_imc_delta_t *out);

/* Sum of event @e over every box of @d -- the socket aggregate the bandwidth
 * harness used to be the only view of. PURE. */
int64_t plat_imc_sum(const plat_imc_delta_t *d, int e);

/* The box slot with the largest event-@e delta, or -1 when @d has no box with
 * a positive value. @val (may be NULL) receives that delta, @runner (may be
 * NULL) the second largest. PURE. */
int plat_imc_dominant(const plat_imc_delta_t *d, int e,
                      int64_t *val, int64_t *runner);

/* config = event | perf_umask[7:0] << 8 | perf_umask[31:8] << 32 -- the PMU's
 * own `umask` format field, "config:8-15,32-55". PURE, and exported because
 * it is the one place a combined umask can be silently truncated. */
uint64_t plat_imc_pack_config(const plat_imc_evt_t *e);

/* Stop / start every live counter of @m through PERF_EVENT_IOC_DISABLE /
 * _ENABLE. This is the perf-side WINDOW BOUNDARY, and it exists because
 * whether MSR 0x2ff0 gates the perf uncore boxes is a property of the part
 * and the kernel, not something a measurement may assume: bracketing with
 * both makes the counted region the same region either way. Returns the
 * number of fds the ioctl succeeded on, or -1 on a bad argument. */
int plat_imc_enable(plat_imc_t *m, int on);

/* ---- per-event readback status ------------------------------------------
 *
 * plat_imc_snap() answers "what is the count"; it CANNOT answer "was this
 * count trustworthy for THIS window". Three different things all read back as
 * a plausible number through it: an fd that never opened (cell left 0), a
 * read() that failed mid-run (previous value kept), and a counter the kernel
 * rotated off the box (value scaled back up from a shorter `running`).
 * plat_imc_mux_frac() collapses the last one to a single handle-wide worst
 * ratio and the first two are invisible.
 *
 * A short WORK/IDLE window cannot use a handle-wide average: the run may be
 * clean for seven boxes and rotated on the eighth, and the window that matters
 * is 50 us long, not the process lifetime. So this pair returns the RAW,
 * UNSCALED value plus that event's own enabled/running nanoseconds and a
 * read_ok flag, per (box, event). Subtract two of them to get the window's
 * own enabled/running increments, and REFUSE the window when they differ --
 * which is what doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md §5.2
 * requires and what plat_imc_snap() alone cannot support.
 *
 * plat_imc_snap() is unchanged and every existing caller keeps its behaviour.
 */
typedef struct {
    int      nbox;
    uint64_t raw[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];        /* UNSCALED value */
    uint64_t enabled_ns[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
    uint64_t running_ns[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
    uint8_t  read_ok[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];    /* 0 = no fd / read failed */
} plat_imc_status_t;

/* plat_imc_snap(), plus @st filled with the per-event raw/enabled/running/ok
 * above. @out may be NULL when only the status is wanted; @st may be NULL,
 * which makes this exactly plat_imc_snap(). Returns 0, or -1 on a bad
 * argument. */
int plat_imc_snap_status(plat_imc_t *m, plat_imc_snap_t *out,
                         plat_imc_status_t *st);

/* The window between two status snapshots, for one (box slot, event slot):
 * @d_raw / @d_enabled / @d_running receive @b minus @a (any may be NULL).
 *
 * Returns 1 when the window is CLEAN -- both reads succeeded and the enabled
 * and running increments are equal and non-zero, i.e. the counter was live for
 * the whole window with no multiplexing. Returns 0 otherwise, and a caller
 * must then mark that (box, event) unavailable rather than publishing a
 * scaled estimate. PURE. */
int plat_imc_status_window(const plat_imc_status_t *a,
                           const plat_imc_status_t *b, int box, int evt,
                           int64_t *d_raw, uint64_t *d_enabled,
                           uint64_t *d_running);

void plat_imc_close(plat_imc_t *m);

#endif /* __PLAT_PMON_IMC_H__ */
