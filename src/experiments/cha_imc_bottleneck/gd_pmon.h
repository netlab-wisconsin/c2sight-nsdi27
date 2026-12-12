/**
 * File: src/experiments/cha_imc_bottleneck/gd_pmon.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §5.1.
 *   Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §1.
 *
 *   ONE MEASUREMENT WINDOW OVER THREE KINDS OF BOX: the home socket's CHAs
 *   (MSR), its memory controllers (perf uncore_imc_N) and its mesh-to-memory
 *   boxes (perf uncore_m2m_N).
 *
 *   WHY ONE WINDOW COVERS ALL THREE. The global PMON freeze (MSR 0x2ff0 bit 0)
 *   gates the perf uncore boxes exactly as it gates the CHA MSR counters, so
 *   the CHA freeze shutter IS the shutter for the iMC and M2M boxes too. That
 *   is normally a trap (a tool holding the shutter closed makes every later
 *   perf uncore read return 0); here it is the mechanism.
 *
 *   TWO PHYSICAL PASSES, NOT SIX (plan §1). ds §5.1 names six counter groups;
 *   CHA, M2M and iMC are different boxes with independent 4-counter budgets,
 *   so the six groups fit in two passes. `base` carries the four counters
 *   every formal cell must have (path identity, memory-side path, placement
 *   vector) in ONE window, which makes the cross-pass tolerance an identity
 *   for them rather than something to be forgiven.
 *
 *   FOUR PASSES SINCE 2026-09-01, and a fourth kind of box. dram_rw_bwlat's
 *   write-probe extension added `queue_write` (CHA WBQ, iMC WPQ, UPI Tx
 *   buffers and link power state) and `deep` (queue not-empty / full cycles
 *   and the structural retry classes), plus UPI link boxes on BOTH packages
 *   for the three non-base passes. `base` and `queue` are untouched -- see the
 *   note above gd_pass_t.
 *
 *   SLOT ORDER IS PART OF THE CONTRACT -- the reducer reads columns, not
 *   names, so these enums and the tables in gd_pmon.c must move together.
 *   TOR_OCCUPANCY is counter-0 only, which is why it is slot 0 of `queue`.
 */

#ifndef GD_PMON_H
#define GD_PMON_H

#include <stdint.h>
#include <stdio.h>

#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"

/*
 * THE TWO PASSES BELOW `GD_PASS_QUEUE` ARE APPENDED, NEVER INSERTED, and the
 * `base` and `queue` tables are frozen byte-for-byte. cha_imc_bottleneck and
 * dram_bwlat both index GD_CHA_Q_* / GD_IMC_Q_* slots and both write
 * gd_pass_name() straight into a published `pass_id` column, so renumbering or
 * re-spelling either of them would silently re-label two campaigns' frozen
 * CSVs. dram_rw_bwlat's write-probe extension (2026-09-01) needed a write-side
 * queue pass and a reason-bit pass; it got two NEW enum values.
 *
 * `queue` IS THE READ-SIDE QUEUE PASS. It carries RPQ occupancy/inserts and
 * the RRQ ingress pair. dram_rw_bwlat calls it `queue_read` in its own
 * vocabulary (rw_pass_name()), because that experiment publishes a
 * `queue_write` beside it and a bare "queue" would not say which; the string
 * gd_pass_name() returns is unchanged for every other caller.
 */
typedef enum {
    GD_PASS_BASE     = 0,
    GD_PASS_QUEUE    = 1,   /* read-side queue; dram_rw_bwlat: "queue_read"  */
    GD_PASS_QUEUE_WR = 2,   /* write-side queue: WBQ, WPQ, UPI buffers       */
    GD_PASS_DEEP     = 3,   /* reason bits: queue not-empty / full, retries  */
    GD_PASS_N        = 4
} gd_pass_t;

/* "base" / "queue" / "queue_write" / "deep" / "?" */
const char *gd_pass_name(gd_pass_t p);
int         gd_pass_parse(const char *s, gd_pass_t *out);

/* CHA slots -- `base` */
enum { GD_CHA_B_HITME_LOOKUP = 0, GD_CHA_B_HITME_HIT, GD_CHA_B_DIR_LOOKUP,
       GD_CHA_B_CLOCKTICKS };
/* CHA slots -- `queue`. Slot 0 is the occupancy (counter-0 only). Every one of
 * the four is the RRQ class: both actors sit on the REQUESTER socket and their
 * lines are homed on the other one, so they reach the home CHA over UPI and
 * are inserted into its REMOTE request queue -- the IA class does not see them
 * at all (measured, see the table's comment in gd_pmon.c). */
enum { GD_CHA_Q_TOR_OCC = 0, GD_CHA_Q_TOR_INS, GD_CHA_Q_RXC_INS,
       GD_CHA_Q_RXC_REJ };
/* iMC slots -- `base` */
enum { GD_IMC_B_CAS_RD = 0, GD_IMC_B_CAS_WR, GD_IMC_B_RPQ_INS, GD_IMC_B_N };
/* iMC slots -- `queue`. RPQ occupancy has no PCH0|PCH1 umask: sum the two. */
enum { GD_IMC_Q_RPQ_OCC0 = 0, GD_IMC_Q_RPQ_OCC1, GD_IMC_Q_RPQ_INS,
       GD_IMC_Q_WPQ_INS };
/* CHA slots -- `queue_write`. Slot 0 is RxC_OCCUPANCY, counter-0 only, same
 * restriction that pins TOR_OCCUPANCY to slot 0 of `queue`. The class is WBQ:
 * the home CHA's REMOTE write-back queue, which is where a writeback arriving
 * over UPI lands. Slot 3 repeats `queue`'s RRQ ingress count so the two queue
 * passes share one ingress anchor. */
enum { GD_CHA_W_RXC_OCC_WBQ = 0, GD_CHA_W_RXC_INS_WBQ, GD_CHA_W_RXC_REJ_WBQ,
       GD_CHA_W_RXC_INS_RRQ };
/* iMC slots -- `queue_write`. WPQ occupancy, like RPQ's, has no combined
 * umask: sum PCH0 and PCH1. Slot 3 is CAS_WR, this pass's cross-pass anchor
 * against `base` (`queue`'s anchor is RPQ_INSERTS, which `base` also carries).
 */
enum { GD_IMC_W_WPQ_OCC0 = 0, GD_IMC_W_WPQ_OCC1, GD_IMC_W_WPQ_INS,
       GD_IMC_W_CAS_WR };
/* CHA slots -- `deep`. Slot 0 again the counter-0-only occupancy, here of the
 * RRQ; then the two structural retry classes and the RRQ insert anchor. */
enum { GD_CHA_D_RXC_OCC_RRQ = 0, GD_CHA_D_REQ_RETRY, GD_CHA_D_OTHER_RETRY,
       GD_CHA_D_RXC_INS_RRQ };
/* iMC slots -- `deep`: how long each queue was occupied at all, and how long
 * the write queue was FULL (an admission stall, one event per half-channel). */
enum { GD_IMC_D_RPQ_NE = 0, GD_IMC_D_WPQ_NE, GD_IMC_D_WPQ_FULL0,
       GD_IMC_D_WPQ_FULL1 };
/* M2M slots -- ALL FOUR PASSES. The M2M table is deliberately pass-invariant,
 * which makes m2m_imc_reads the one counter every pass of one logical cell
 * shares -- i.e. the universal cross-pass anchor for G_PMON_PASS_MATCH. */
enum { GD_M2M_DIR_LOOKUP = 0, GD_M2M_IMC_READS, GD_M2M_PREFCAM_INS,
       GD_M2M_PREFCAM_DROP };

/* UPI slots. `base` programs NO UPI boxes (gd_pmon_nupi() returns 0 there):
 * the base pass is the one every formal cell must have, and adding six more
 * perf fds per cell to it would cost every row for a witness only the path4
 * rows can use. The three other passes each carry four.
 *
 * PER LINK, NOT PER SOCKET. uncore_upi_N indexes the LINK; the socket is
 * chosen when the fd is opened. gd_pmon opens BOTH packages, so a path4 cell
 * can see the requester socket's Tx and the home socket's Rx of the same
 * transfer. Never sum the two -- they are two views of one flow.
 *
 * ALL_DATA IS NOT A BYTE COUNT (plat_pmon_imc.h): one data flit can add up to
 * three to the counter because the umask opens all three slot bits. Publish
 * the raw event delta and never relabel it bytes or flits. */
enum { GD_UPI_Q_TXL_DATA = 0, GD_UPI_Q_RXL_DATA, GD_UPI_Q_TXL_NONDATA,
       GD_UPI_Q_RXL_NONDATA };
enum { GD_UPI_W_TXQ_INS = 0, GD_UPI_W_TXQ_OCC, GD_UPI_W_TXL0P,
       GD_UPI_W_RXL0P };
enum { GD_UPI_D_CLOCKTICKS = 0, GD_UPI_D_RXQ_INS, GD_UPI_D_RXQ_OCC,
       GD_UPI_D_TXQ_OCC };

/* Both packages are opened, so a cross-socket cell can read the requester
 * side's Tx and the home side's Rx of the same transfer. */
#define GD_UPI_SOCKS 2

typedef struct gd_pmon gd_pmon_t;

/**
 * gd_pmon_open - program @cha for @pass and open the iMC/M2M boxes of
 * @home_sock.
 *
 * @cha: an OPEN plat_cha_t owned by the caller. This function REPROGRAMS it
 *       (both sockets, as plat_cha_program always does) and leaves the shutter
 *       CLOSED. gd_pmon_close() does NOT close it.
 *
 * Returns NULL when the CHA program failed or no iMC box opened at all. A
 * PARTIAL iMC open succeeds and is reported by gd_pmon_unavailable(): a
 * counter that never opened reads back 0 and must not be published as a
 * measured zero, so the caller writes those columns EMPTY.
 */
gd_pmon_t *gd_pmon_open(plat_cha_t *cha, int home_sock, gd_pass_t pass);
void       gd_pmon_close(gd_pmon_t *m);

/* Snapshot the start and OPEN the shutter. Everything from here to
 * gd_pmon_end() counts, on all three kinds of box. */
void gd_pmon_begin(gd_pmon_t *m);
/* CLOSE the shutter and snapshot the end. */
void gd_pmon_end(gd_pmon_t *m);

/* One completed window. CHA rows are indexed by CHA ID (not a dense slot), so
 * cha[i] is CHA i of the home socket and an inactive slice reads 0. iMC and
 * M2M rows ARE dense slots; box[] maps them to the uncore_<pmu>_N index. */
typedef struct {
    int64_t  cha[PLAT_CHA_MAX][PLAT_CHA_SLOTS];
    int      ncha_active;
    int64_t  imc[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
    int      nimc;
    int      imc_box[PLAT_IMC_MAX_BOX];
    int64_t  m2m[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
    int      nm2m;
    int      m2m_box[PLAT_IMC_MAX_BOX];
    /* UPI is indexed [socket][link], NOT flattened: the whole point of the
     * per-link vector is that one link's Tx and another's Rx are different
     * quantities, and a socket-aggregate throws that away (ds: "每个 link 的
     * 原始向量必须保留，不得只存 socket aggregate"). nupi[s] == 0 means that
     * package's boxes never opened -- write those columns EMPTY, not zero. */
    int64_t  upi[GD_UPI_SOCKS][PLAT_UPI_BOXES][PLAT_IMC_SLOTS];
    int      nupi[GD_UPI_SOCKS];
    int      upi_link[GD_UPI_SOCKS][PLAT_UPI_BOXES];
    uint64_t wall_ns;                 /* begin -> end wall time              */
} gd_win_t;

void gd_pmon_last(const gd_pmon_t *m, gd_win_t *out);

/* (box, event) pairs whose fd never opened. Only 0 should let a placement
 * vector be published. */
int gd_pmon_unavailable(const gd_pmon_t *m);
/* 1 when the M2M boxes could not be opened at all -- the M2M columns are then
 * EMPTY for the whole run rather than zero. */
int gd_pmon_no_m2m(const gd_pmon_t *m);

/* UPI links held on @sock, 0 when this pass programs no UPI (`base`) or the
 * package's boxes did not open. A caller writing UPI columns must branch on
 * this and write EMPTY, never 0: an fd that never opened reads back 0, and a
 * measured 0 is a conclusion. */
int gd_pmon_nupi(const gd_pmon_t *m, int sock);
/* The uncore_upi_N link index behind slot @b of @sock, or -1. */
int gd_pmon_upi_link(const gd_pmon_t *m, int sock, int b);

/* The event table actually programmed, for the manifest. @dom: 0 = CHA,
 * 1 = iMC, 2 = M2M, 3 = UPI. Returns NULL past the end, which is also how a
 * pass that programs no UPI at all answers dom 3. */
const char *gd_pmon_evt_name(gd_pass_t p, int dom, int slot);
/* Dump the whole programmed table as manifest-ready `dom.slot=name/ev/um`
 * lines into @f. */
void gd_pmon_dump_events(gd_pass_t p, FILE *f);

/* ---- window arithmetic (PURE, unit-testable) ---------------------------- */

/* Sum one CHA slot over every CHA of the window. */
int64_t gd_win_cha_sum(const gd_win_t *w, int slot);
/* One CHA. Out-of-range yields 0. */
int64_t gd_win_cha_at(const gd_win_t *w, int cha, int slot);
/* Sum one CHA slot over a set of CHAs. */
int64_t gd_win_cha_set(const gd_win_t *w, const int *cha, int n, int slot);
/* Sum one iMC/M2M slot over every box. */
int64_t gd_win_imc_sum(const gd_win_t *w, int slot);
int64_t gd_win_m2m_sum(const gd_win_t *w, int slot);
/* One iMC box, addressed by its uncore_imc_N index. Returns 0 and sets @ok
 * (may be NULL) to 0 when the window has no such box. */
int64_t gd_win_imc_box(const gd_win_t *w, int box, int slot, int *ok);
/* One UPI link of one package. Out-of-range yields 0 and clears @ok (may be
 * NULL). THERE IS DELIBERATELY NO gd_win_upi_sum(): summing three links, or
 * summing a socket's Tx with its peer's Rx, is exactly the aggregation the
 * per-link vector exists to prevent. */
int64_t gd_win_upi_at(const gd_win_t *w, int sock, int link, int slot, int *ok);

/**
 * gd_win_net - net = loaded - mean(solo_before, solo_after), UNSCALED.
 *
 * The baseline is the mean of the two brackets' RAW counts, deliberately NOT
 * scaled to the loaded window's wall time. A window ends on a sample count, so
 * the probe issues the same number of hops in all three and its own counters
 * are a FIXED per-window quantity; wall-scaling would multiply that fixed part
 * by the loaded/solo duration ratio and over-subtract it. Measured on the
 * 2026-08-27 smoke: wall-scaled, the `SS` unpaced cell read 0.914 iMC read CAS
 * per completed pressure op; unscaled it reads 1.002, and one 64 B cold read is
 * one read CAS. The price is that the AMBIENT half of the baseline is now
 * under-subtracted by (wall_loaded - wall_solo) x ambient_rate, which is the
 * term G_IDLE bounds and the parked rung measures directly. The full argument
 * is in net_cell()'s comment in gd_pmon.c.
 *
 * A negative net is kept signed -- it is information (the bracket caught more
 * ambient than the loaded window did), not something to clamp.
 */
void gd_win_net(const gd_win_t *loaded, const gd_win_t *solo_a,
                const gd_win_t *solo_b, gd_win_t *out);

#endif /* GD_PMON_H */
