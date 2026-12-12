/**
 * File: include/platform/plat_addr_map.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   THE host address decomposition: which CHA slice a physical address homes
 *   to, and which set inside that slice it lands in. Two predicates,
 *   `plat_addr_cha_of()` and `plat_addr_set_of()`, plus the per-line PMON
 *   measurement primitive that produces them.
 *
 *   WHY THIS IS A MODULE AND NOT A PROBE-LOCAL HELPER
 *   -------------------------------------------------
 *   Two independent experiments need the same two predicates:
 *     - the SF set-index nail (doc/writing/appendix/bg_spr_coherence/re_tests/specs/
 *       sf_set_index_nail.md), which MEASURES them, and
 *     - the local-SF per-set way ramp (specs/local_sf_conflict_ways_probe.md
 *       Section 19), which CONSUMES them to enumerate a victim's ~512-line
 *       congruent set instead of flooding 96 MiB.
 *   A congruent-set enumerator that disagrees with the table it was fitted
 *   from is the kind of bug that produces a plausible way count for the wrong
 *   set, so there is one implementation and one on-disk format.
 *
 *   WHAT IS AND IS NOT ASSUMED
 *   ---------------------------
 *   Nothing here is a published hash. `plat_addr_map_t` is a MEASURED table
 *   in XOR-linear form:
 *
 *       cha(pa) = base_cha XOR  XOR   delta[b]
 *                              b in bits(pa ^ base_pa)
 *
 *   `delta[b]` is measured, one PA-bit flip at a time, by
 *   plat_addr_cha_probe(). The XOR form is a HYPOTHESIS about how those
 *   flips compose, and `linear` / `lin_tested` / `lin_ok` record how hard it
 *   was tested (two-bit combinations and random multi-bit offsets). When
 *   `linear` is 0 the model is not usable and callers must fall back to
 *   measuring each line they intend to use -- which is why every consumer
 *   in this repo verifies its candidates by measurement anyway and treats
 *   the model as an enumeration shortcut plus a cross-check.
 *
 *   McCalpin (ACELab TR-2021-03) models SPR as
 *   `slice = BaseSequence[base_index XOR perm]`; his published base sequences
 *   cover 56- and 60-slice parts, not this 32-core one, so his table is not
 *   loaded here. Under SNC the per-cluster slice count is a power of two (16
 *   on this rig), which is the regime where that model degenerates into the
 *   XOR form above -- but that too is a hypothesis, and `linear` is where the
 *   measurement answers it.
 *
 *   VALIDITY WINDOW. A map is measured inside ONE 1 GiB hugepage, which pins
 *   PA[63:30]. `base_pa` records that window and plat_addr_cha_of() returns
 *   -1 for an address outside it: a different 1 GiB page has different high
 *   bits and therefore a different permutation. Do not carry a map across
 *   pages, reboots, or an SNC-mode change.
 *
 *   ABOVE BIT 29 -- THE OPTIONAL HIGH TABLE. `hi_delta[30..63]` plus `c0`
 *   extend the same XOR form over the window index itself:
 *
 *       base_cha(win) = c0 XOR  XOR   hi_delta[b],   win = pa >> 30
 *                              b >= 30, bit b of pa
 *       cha(pa)       = base_cha(win) XOR (the low XOR over PA[29:6])
 *
 *   It is MEASURED the same way the low table is -- one hammer per 1 GiB
 *   window, then a GF(2) fit over the windows a run actually covered -- and
 *   it is OPTIONAL: `c0` is -1 until a fit filled it in, and every map file
 *   written before it existed loads with no high table at all. When there is
 *   no high table plat_addr_cha_of() keeps the one-window behaviour above,
 *   unchanged. When there is one, it works across windows.
 *
 *   NO EXTRAPOLATION. A fit only identifies the high bits that actually VARY
 *   over the covered windows; every other hi_delta[b] stays -1, and any PA
 *   with such a bit set gets -1 rather than a guess. A machine with 256 GiB
 *   of DRAM identifies roughly PA[37:30] and nothing above it, so a map fitted
 *   here must not be used on an address outside the memory it was fitted from
 *   -- and it cannot be, because the unmeasured bit returns -1.
 *
 *   SET INDEX. `set_lo`/`set_hi` are the VERIFIED set-index bit range, not an
 *   assumption -- they start at 0 (unset) and are only filled in by a probe
 *   that ran the per-bit congruence scan. Kim et al. (USENIX Sec 2025) report
 *   PA[16:6] on another SPR part; that is the expectation to test, not the
 *   value to hard-code.
 */

#ifndef __PLAT_ADDR_MAP_H__
#define __PLAT_ADDR_MAP_H__

#include <stdint.h>

#include "platform/plat_pmon_cha.h"

/* PA bits a 1 GiB page leaves free, below the page pin at bit 30. Bit 6 is
 * the first bit above the 64 B line offset. */
#define PLAT_ADDR_BIT_LO   6
#define PLAT_ADDR_BIT_HI   29
#define PLAT_ADDR_WIN_MASK (((1ULL << (PLAT_ADDR_BIT_HI + 1)) - 1) & \
                            ~((1ULL << PLAT_ADDR_BIT_LO) - 1))

typedef struct {
    uint64_t base_pa;        /* window base; the PA whose slice is base_cha  */
    int      base_cha;       /* -1 until measured                            */
    int      delta[64];      /* delta[b] = cha(base ^ 1<<b) ^ base_cha; -1 unset */
    int      sock;           /* package the CHA ids belong to                */
    int      node;           /* NUMA node the window was allocated on        */
    int      nslice;         /* distinct slices observed in the window       */
    int      linear;         /* 1 = every composition test matched the XOR   */
    int      lin_tested;     /* compositions tested                          */
    int      lin_ok;         /* compositions that matched                    */
    int      set_lo;         /* verified set-index low bit  (0 = not verified)*/
    int      set_hi;         /* verified set-index high bit                  */
    /* The optional high table. c0 = -1 means "not fitted"; hi_delta[b] = -1
     * means "bit b never varied over the covered windows", which is NOT the
     * same as "bit b does nothing" -- see NO EXTRAPOLATION above. */
    int      c0;             /* cha of PA 0 under the fit; -1 until fitted   */
    int      hi_delta[64];   /* hi_delta[b] for b in [30,63]; -1 unset       */
    int      hi_windows;     /* windows the fit consumed (0 = no fit)        */
    int      hi_residual;    /* windows the fit could NOT reproduce          */
} plat_addr_map_t;

/* Zero the map into the "nothing measured yet" state (base_cha = -1, every
 * delta = -1, set_lo = set_hi = 0). */
void plat_addr_map_init(plat_addr_map_t *m);

/* The XOR-composed slice of @pa.
 *
 * WITHOUT a high table (c0 < 0): -1 unless @pa is inside the measured 1 GiB
 * window, exactly as before.
 * WITH one: valid across windows, and -1 only when a needed delta -- low or
 * high -- was never measured.
 * Also -1 when the map is empty. PURE: no I/O, no hardware. */
int plat_addr_cha_of(const plat_addr_map_t *m, uint64_t pa);

/* The XOR of delta[b] over the set bits of PA[29:6] -- i.e. everything the
 * slice owes to the address INSIDE its 1 GiB window. This is the half a
 * window census divides out to recover base_cha from one measured line:
 *     base_cha(win) = cha_measured(pa) XOR plat_addr_low_xor(m, pa)
 * Returns -1 when a needed delta was never measured. PURE. */
int plat_addr_low_xor(const plat_addr_map_t *m, uint64_t pa);

/* base_cha of @pa's 1 GiB window from the fitted high table, or -1 when there
 * is no fit or when a high bit that @pa sets was never identified. Never
 * extrapolates. PURE. */
int plat_addr_base_cha_of(const plat_addr_map_t *m, uint64_t pa);

/* The set index of @pa under the VERIFIED bit range. Returns 0xFFFFFFFF when
 * the range was never verified -- callers must not silently fall back to a
 * guessed PA[16:6]. PURE. */
uint32_t plat_addr_set_of(const plat_addr_map_t *m, uint64_t pa);

/* Number of sets implied by the verified range, or 0 when unverified. */
uint32_t plat_addr_nsets(const plat_addr_map_t *m);

/**
 * plat_addr_map_rebase - copy @in to @out with the window moved to the 1 GiB
 * page containing @window_pa.
 *
 * base_pa becomes the page base (PA[63:30] of @window_pa, low bits dropped)
 * and base_cha becomes plat_addr_base_cha_of(in, base_pa); every low delta,
 * the set range, `linear` and the high table are carried over unchanged. On
 * this machine the low table is the SAME in every window (cha_hash_verify,
 * 2026-08-22: one XOR table over PA[37:6], residual 0 over 245 windows),
 * which is the whole reason a map can move. The walker solver starts its
 * elimination from base_pa, so this is how a family is solved for a window
 * the run allocated rather than the window the map was measured in.
 *
 * Returns 0, or -1 when @in has no high table (c0 < 0), no base_cha, or the
 * high table cannot answer for that window (a bit it never saw vary). PURE.
 */
int plat_addr_map_rebase(const plat_addr_map_t *in, uint64_t window_pa,
                         plat_addr_map_t *out);

/* Persist / restore as a small `key value` text file, so a probe that only
 * CONSUMES the map (the Section 19 way ramp) does not have to re-measure it.
 * Both return 0 on success, -1 on an I/O or format error. A loaded map is
 * only valid for the same 1 GiB window: plat_addr_cha_of() enforces that by
 * comparing base_pa, so a stale file yields -1 rather than a wrong slice. */
int plat_addr_map_save(const plat_addr_map_t *m, const char *path);
int plat_addr_map_load(plat_addr_map_t *m, const char *path);

/* ---- the measurement primitive -------------------------------------------
 *
 * Which CHA does @va home to? @k iterations of (load; CLFLUSH; MFENCE) inside
 * the PMON freeze shutter, then argmax of counter @slot on socket @sock.
 *
 * The caller must have: opened and PROGRAMMED @h with an event that lights
 * the home CHA of a demand read (REQUESTS.READS or TOR_INSERTS.IA), pinned
 * and ramped itself to a core on @sock, and disabled that core's prefetchers
 * -- a prefetcher turns one line's loop into a neighbourhood's and smears the
 * argmax across the slices its neighbours hash to.
 *
 * Returns the CHA id, or -1 when no slice dominates (winner < @k/4, or winner
 * < 2x runner-up). @hit / @runner (may be NULL) receive the winning and
 * runner-up deltas, so a caller can report HOW dominant the winner was rather
 * than only that it existed.
 */
int plat_addr_cha_probe(plat_cha_t *h, int sock, int slot,
                        volatile uint64_t *va, int k,
                        int64_t *hit, int64_t *runner);

#endif /* __PLAT_ADDR_MAP_H__ */
