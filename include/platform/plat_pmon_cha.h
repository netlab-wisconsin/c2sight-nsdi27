/**
 * File: include/platform/plat_pmon_cha.h
 * Author: Peichen Guo
 * Description:
 *   The ONE CHA uncore-PMON implementation. (CHA = Caching/Home Agent, the
 *   per-slice uncore box that owns a share of the LLC, the snoop filter and
 *   the home-agent pipeline; all our coherence counters live in it.)
 *
 *   WHY THIS MODULE EXISTS
 *   -----------------------
 *   Nine probes in this repo carry a byte-for-byte copy of the same ~90-line
 *   CHA programming/snapshot block: a `g_fd[2]` MSR-fd pair, a
 *   `g_cha_active[2][NUM_CHA]` map, `program_socket()`, `snap()` and
 *   `delta_set()`. Nine copies means nine chances to fix a bug in one place
 *   and eight places where it stays broken — which is exactly what happened
 *   (see below). This module is the single copy; probes call it instead.
 *
 *   THE BUG THIS MODULE FIXES
 *   --------------------------
 *   CHA counter read-back on this Sapphire Rapids part carries GARBAGE ABOVE
 *   BIT 47. The counters are architecturally 48-bit, but a read occasionally
 *   returns junk in the upper 16 bits (observed as +/-2^55 in a delta). Two
 *   raw 64-bit snapshots subtracted across such a read produce a figure that
 *   is ~10^16 counts wrong — and because most figures are reported as a
 *   per-CHA sum, ONE glitched read poisons the whole socket's number for that
 *   window.
 *
 *   Exactly ONE of the nine copies masked it: `d48()` in
 *   src/sr_probe/hitme_warm_cold_probe.c. The other EIGHT subtracted raw
 *   values. Centralising the subtraction in plat_cha_delta() makes the mask
 *   universal — after this module, a CHA counter is never differenced
 *   anywhere else.
 *
 *   WHY plat_cha_delta() TAKES TWO SNAPSHOTS INSTEAD OF READING HARDWARE
 *   --------------------------------------------------------------------
 *   The mask/clamp rule is the part that was wrong for years, so it is the
 *   part that must be unit-tested. Splitting "read the MSRs" (impure, needs
 *   root, needs the box idle) from "difference two snapshots" (pure) lets the
 *   arithmetic be tested on a laptop with no privileges and no hardware.
 *   plat_cha_delta / plat_cha_sum / plat_cha_at touch no globals and do no
 *   I/O — keep it that way.
 *
 *   TYPICAL USE (the "freeze shutter" methodology)
 *   ----------------------------------------------------------------
 *       plat_cha_t *h = plat_cha_open(2);
 *       plat_cha_uncore_pin(h, 0x17);         // 2.3 GHz; before any timing
 *       plat_cha_program(h, evts, 4);         // leaves the shutter CLOSED
 *       plat_cha_snap(h, &a);
 *       plat_cha_shutter(h, 0);               // open: counters run
 *       do_work();
 *       plat_cha_shutter(h, 1);               // closed: counters frozen
 *       plat_cha_snap(h, &b);
 *       plat_cha_delta(&a, &b, &d);           // d = b - a, masked + clamped
 *       int64_t n = plat_cha_sum(&d, 1, SLOT_INSERTS);
 *       plat_cha_close(h);                    // restores uncore + UNFREEZES
 *
 *   Needs root (/dev/cpu/N/msr) for everything except the delta helpers.
 *   Only ONE process may own the CHA PMON at a time — the boxes are global
 *   hardware, and a second programmer silently re-encodes your events.
 */

#ifndef __PLAT_PMON_CHA_H__
#define __PLAT_PMON_CHA_H__

#include <stdint.h>

/* Probe up to 64 CHA slices and let the control read-back decide which exist,
 * rather than hard-coding this SKU's 60. SPR SKUs differ in CHA count, and an
 * absent slice simply reads its control register back as 0 -> inactive. */
#define PLAT_CHA_MAX     64

/* A CHA box has 4 general counters. TOR_OCCUPANCY is counter-0 ONLY (uncore
 * guide Table 2-76) — put it in slot 0 or it silently reads 0. */
#define PLAT_CHA_SLOTS   4

#define PLAT_CHA_SOCKETS 2

/* One counter slot's programming. @umask_ext is the extended umask, bits
 * [63:32] of the control register, and it is ALREADY SHIFTED by the caller:
 * the repo's TOR_XTRA_* constants are raw [57:32] values that must be shifted
 * by TOR_XTRA_SHIFT, so pass `(uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT`. It is
 * OR'd in verbatim — no shifting or masking happens here, because the ext
 * field is a patchwork of one-bit filters plus an 11-bit opcode and any
 * "helpful" re-derivation is how the loc/rem polarity landmine bites (see
 * plat_msr.h). @name is for the caller's own reporting; this module only
 * carries it. */
typedef struct {
    const char *name;
    uint8_t     event;
    uint8_t     umask;
    uint64_t    umask_ext;
} plat_cha_evt_t;

/* Raw counter read-back. Inactive CHAs and unprogrammed slots read 0. */
typedef struct {
    uint64_t c[PLAT_CHA_SOCKETS][PLAT_CHA_MAX][PLAT_CHA_SLOTS];
} plat_cha_snap_t;

/* Masked, clamped difference of two snapshots. Signed only so a caller can
 * subtract an IDLE window from a WORK window without a second type; the values
 * plat_cha_delta() itself produces are never negative. */
typedef struct {
    int64_t d[PLAT_CHA_SOCKETS][PLAT_CHA_MAX][PLAT_CHA_SLOTS];
} plat_cha_delta_t;

typedef struct plat_cha plat_cha_t;

/* Open one MSR fd per socket, against the FIRST CPU of that package (the CHA
 * MSR space is package-scoped, so any CPU in the package addresses the same
 * boxes — but it must be a CPU of THAT package). @nsock is clamped to
 * [1, PLAT_CHA_SOCKETS]. Returns NULL if a package has no CPU or /dev/cpu/N/msr
 * cannot be opened (not root, or the msr module is not loaded). */
plat_cha_t *plat_cha_open(int nsock);

/* Change a package's MSR access CPU outside measured windows. Package identity
 * is checked before replacing the fd. Using the active control CPU avoids a
 * cross-core MSR access for that package. Returns 0 or -1. */
int plat_cha_set_access_cpu(plat_cha_t *h, int sock, int cpu);

typedef struct {
    uint64_t midpoint_ns, span_ns; /* CLOCK_MONOTONIC brackets of ONE write */
} plat_cha_boundary_t;

/* One socket's shutter, with optional call brackets. Returns the MSR write
 * status, 0 or -1. Other sockets are untouched. */
int plat_cha_shutter_socket(plat_cha_t *h, int sock, int closed,
                            plat_cha_boundary_t *boundary);

/* Program every CHA of every open socket with @nevts events, slot e = evts[e].
 * Freezes first (a control write while counting yields a partially-programmed
 * box), resets the unit control and the counters, then writes the controls, so
 * the module returns with the shutter CLOSED and the counters at 0.
 *
 * A CHA counts as ACTIVE if its slot-0 control reads back nonzero; disabled or
 * non-existent slices read back 0 and are skipped by every later snapshot.
 *
 * Returns the total number of active CHAs across all open sockets, or -1 on a
 * bad argument (including @nevts > PLAT_CHA_SLOTS — that is a caller bug and
 * clamping it would silently drop an event the caller believes it programmed).
 * Per-socket counts come from plat_cha_nactive(). */
int plat_cha_program(plat_cha_t *h, const plat_cha_evt_t *evts, int nevts);

/* THE SAME PROGRAM, WITH THE PER-CHA THREAD/CORE-ID FILTER SET.
 *
 * @tid < 0 (PLAT_CHA_TID_OFF) is exactly plat_cha_program(): FILTER0 is
 * written ZERO and no slot gets tid_en. @tid >= 0 writes that value into every
 * CHA's FILTER0 (offset 0xE) and sets the control register's tid_en bit (16)
 * on every programmed slot, so all four counters of the box see one core.
 *
 * WHY THE TID IS A PARAMETER AND NOT A FIELD OF plat_cha_evt_t.  The ds
 * (2026-08-25 update §8) writes it as a per-event field with -1 meaning "off".
 * Two things make that unsafe here and neither is hypothetical:
 *   1. Every event table in this repo is a brace initializer of four members,
 *      so a new trailing field is ZERO for all of them -- and tid 0 is a legal
 *      core-ID, i.e. every existing probe would silently start counting core 0
 *      only. "Off" has to be the zero value or the default is a landmine.
 *   2. BW_PMON_GROUPS is typed cha_mon_evt_t and home_interf_probe casts it
 *      straight to `const plat_cha_evt_t *`. The two structs are layout-
 *      identical BY CONVENTION, not by a shared definition, so growing one of
 *      them and not the other turns that cast into an out-of-bounds read with
 *      no diagnostic.
 * A parameter also enforces the ds's own rule that a pass is either all-tid or
 * no-tid with ONE tid value (§5), instead of leaving four slots free to
 * disagree.
 *
 * Build the value with CHA_FILTER0_TID(core_id, thread) from plat_msr.h, where
 * core_id is the SOCKET-SCOPED core id -- plat_cpu_core_id(cpu), not the Linux
 * cpu number (ds §10 item 24; whether sysfs core_id is the id the CHA means is
 * what gate U10 decides).
 *
 * Returns what plat_cha_program() returns, or -1 if @tid does not fit the
 * 10-bit field. Undoing it is not optional: see plat_cha_close(). */
#define PLAT_CHA_TID_OFF (-1)
int plat_cha_program_tid(plat_cha_t *h, const plat_cha_evt_t *evts, int nevts,
                         int tid);

/* The tid actually written by the last plat_cha_program_tid(), or
 * PLAT_CHA_TID_OFF. For the run manifest, so a reader can tell a class-average
 * column from a one-core column without re-deriving it. */
int plat_cha_tid_written(const plat_cha_t *h);

/* The freeze shutter. @closed = 1 freezes (counters stop), 0 opens them. Open
 * it ONLY around the region of interest: ambient uncore traffic is heavy-tailed
 * across CHAs, so every extra microsecond of open shutter is noise added to a
 * per-CHA figure. */
void plat_cha_shutter(plat_cha_t *h, int closed);

/* Read every active CHA's programmed counters into @out. @out is fully zeroed
 * first, so inactive CHAs and unprogrammed slots are 0 rather than stale.
 * Costs one pread per counter (~1 us each) — snapshot OUTSIDE the timed region,
 * with the shutter closed. */
void plat_cha_snap(plat_cha_t *h, plat_cha_snap_t *out);

/* Read ONE programmed slot of every active CHA on @sock into out[PLAT_CHA_MAX]
 * (raw 48-bit counters; inactive CHAs read 0). The cheap sibling of
 * plat_cha_snap(): a full snapshot is ~1 ms of preads, this is ~64 preads —
 * for loops that only need "which CHA's counter moved" (e.g. a home-CHA
 * calibration that probes one line per window). Values are RAW read-backs, so
 * the caller masks to 48 bits exactly like plat_cha_delta() does; out-of-range
 * @sock/@slot yields all zeros. */
void plat_cha_snap_slot(plat_cha_t *h, int sock, int slot, uint64_t *out);

/* ONE counter of ONE box, raw. The cheapest read there is: a single ~1 us
 * pread, versus ~64 for plat_cha_snap_slot() and ~1 ms for a full snapshot.
 *
 * IT IS FOR SAMPLING A COUNTER WHILE THE SHUTTER IS OPEN. A measurement whose
 * validity depends on the load being STEADY -- a bandwidth or turnover rate
 * quoted as a window mean -- has to show that the window was not one burst
 * and a long silence, and the only way to show that is to read the counter
 * inside the window, on a short bin. A full snapshot per bin costs more time
 * than the bin, so it would be the thing being measured; this is not.
 *
 * The value is the RAW read-back, so the caller masks to 48 bits and
 * differences exactly as plat_cha_delta() does -- the read-back garbage above
 * bit 47 that plat_cha_delta() exists to mask is present here too, and a
 * caller that subtracts two raw values without masking gets the same 10^16
 * spike. Returns 0 for an inactive CHA, an out-of-range index, or an
 * unprogrammed slot -- all of which are indistinguishable from a genuine 0,
 * so use it only on a (cha, slot) plat_cha_program() confirmed. */
uint64_t plat_cha_read_one(plat_cha_t *h, int sock, int cha, int slot);

/* out = b - a, per (socket, cha, slot). PURE: no I/O, no globals, no handle.
 *
 * Both snapshots are masked to 48 bits BEFORE the subtraction (the read-back
 * garbage above bit 47 described in the file header), and a difference that
 * comes out negative is clamped to 0 — a counter cannot do negative work, so
 * "backwards" only ever means a glitched read, a counter reset between the two
 * snapshots, or another process reprogramming the box.
 *
 * TRADE-OFF, stated so nobody re-derives it: a genuine 48-bit wraparound also
 * looks backwards and is also clamped to 0. That is deliberate. Wrapping 2^48
 * counts needs ~10^14 events in one window, which no measurement window here
 * comes within nine orders of magnitude of; losing one window to a clamp is far
 * cheaper than admitting a 10^16 spike into a per-CHA sum. */
void plat_cha_delta(const plat_cha_snap_t *a, const plat_cha_snap_t *b,
                    plat_cha_delta_t *out);

/* Sum one slot over ALL CHAs of ONE socket. Out-of-range @sock/@slot yield 0.
 * Note that summing ~34 active CHAs is where the noise lives — prefer a
 * single localized home CHA via plat_cha_at() when the figure concentrates
 * there. */
int64_t plat_cha_sum(const plat_cha_delta_t *d, int sock, int slot);

/* One (socket, cha, slot) cell. Out-of-range indices yield 0 rather than
 * reading past the array — callers routinely pass a CHA id that came from a
 * PA->CHA hash hammer, which returns -1 when it cannot localize. */
int64_t plat_cha_at(const plat_cha_delta_t *d, int sock, int cha, int slot);

/* Active CHAs on @sock after plat_cha_program(); 0 before it, or for a socket
 * that was never opened. */
int plat_cha_nactive(const plat_cha_t *h, int sock);

/* The ids of the active CHAs on @sock, in ascending order, at most @max of
 * them. Returns the count (== plat_cha_nactive when @max is large enough).
 * Needed by callers that write per-CHA rows: they must emit only CHAs that
 * exist, so a reader can tell "present but zero" from "not there". */
int plat_cha_active_list(const plat_cha_t *h, int sock, int *out, int max);

/* Pin the uncore (mesh + CHA + iMC) clock by setting MSR 0x620 min ratio = max
 * ratio. @ratio is the raw 100 MHz multiplier (0x17 = 2.3 GHz); 0 means "use
 * this part's current max ratio field".
 *
 * WHY: uncore DVFS otherwise modulates every figure whose unit is uncore
 * cycles — TOR occupancy, CLOCKTICKS-derived periods, any mesh-hop delta — so
 * a read-vs-write or near-vs-far comparison can invert on frequency drift
 * alone. Pin before the first measurement, not between arms. The previous
 * value is saved for plat_cha_close()/plat_cha_uncore_restore(); calling pin
 * twice does not overwrite the saved value. */
void plat_cha_uncore_pin(plat_cha_t *h, uint64_t ratio);

void plat_cha_uncore_restore(plat_cha_t *h);

/* The SAME uncore pin, without a CHA handle.
 *
 * Three probes now need the mesh/CHA/iMC clock held still while they time
 * memory (host_bw_lat, host_hdm_bw_lat, home_interf) and only the ones that
 * take a CHA figure own a plat_cha_t. Rather than a third hand-copied
 * write_msr(0x620) block, they call this: it opens one msr fd per package via
 * plat_cpu_first_of_pkg(), applies the identical min-ratio = max-ratio = @ratio
 * edit, and saves the previous value.
 *
 * PROCESS-GLOBAL, and pin/restore must be paired. A second pin does not
 * overwrite the saved value, so restore always returns the machine to the
 * ratio it had before the FIRST pin. Returns 0 when every package took it.
 *
 * The pin outlives the process if the restore is skipped (SIGKILL, machine
 * check), so callers should also restore from an atexit/signal path — an
 * uncore left pinned at 2.3 GHz is a power bill, not a correctness bug, but a
 * later run that assumes DVFS is live will read the wrong baseline. */
int  plat_uncore_pin_all(uint64_t ratio);
void plat_uncore_restore_all(void);

/* Restore the uncore ratio, REOPEN the freeze shutter, and close the fds.
 *
 * The unfreeze is not optional politeness. The global freeze bit (MSR 0x2ff0
 * bit 0) is package state that survives process exit: a tool that exits frozen
 * leaves EVERY programmable uncore counter on that socket reading 0 for every
 * later tool and for `perf` itself, with no error anywhere. That trap cost this
 * project a day; closing here is where it gets fixed for
 * everyone. */
void plat_cha_close(plat_cha_t *h);

#endif /* __PLAT_PMON_CHA_H__ */
