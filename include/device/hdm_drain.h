/**
 * File: include/device/hdm_drain.h
 * Author: Peichen Guo
 * Description:
 *   L1 drain for the device-side event frames that carry a TIMESTAMP: the
 *   HDM-AXI monitor (BAR2 0x300) and the traffic generator's self-report
 *   trace (0x2C8). One background thread pops both, decodes each beat into
 *   the shared `trace_evt_t` record, and appends it to a caller-owned
 *   capture buffer.
 *
 *   WHY THIS IS NOT clst_mon. clst_mon owns the four CLST channels as well,
 *   dumps on its own schedule, and — because it drains the TGEN frame
 *   unconditionally — cannot be pointed at the HDM frame alone. A loaded
 *   bandwidth cell needs exactly that: the TGEN ring has no address filter,
 *   so an open-loop antagonist floods it in microseconds, while the HDM ring
 *   DOES have one (§7.1.1) and can be windowed to the victim's own lines.
 *   This module is the narrow instrument for that case; clst_mon stays the
 *   right tool when the CLST channels are the point.
 *
 *   THE DROP RULE, WHICH IS THE WHOLE REASON THE CALLER MUST DO ARITHMETIC.
 *   Both rings are 1024 deep and drop silently on full: the HDM frame's
 *   STATUS word carries beat_valid and seq and NOTHING ELSE — no overflow
 *   flag, no drop counter (hdm_monitor.sv:234 vs :303). Host draining costs
 *   4 MMIO round trips per beat (~5-8 us), so the ceiling is ~150-200 K
 *   beats/s. A caller MUST therefore
 *     (a) pace the traffic it traces below that ceiling, and
 *     (b) publish a coverage ratio — beats captured over beats the device
 *         says it issued — as the only available drop witness.
 *   A trace without (b) cannot tell a quiet device from a full ring.
 *
 *   Register maps: include/device/hdm_monitor.h (0x300 frame + filter),
 *   include/device/traffic_generator.h (TGEN_TRACE_* 0x2C8 frame),
 *   include/device/clst_monitor_host.h (the global 0x080 run control and the
 *   shared 48-bit timer that stamps all three).
 *
 *   Threading: one instance per process, same rule as clst_mon — the frames
 *   are single-reader by construction (a pop is destructive).
 */
#ifndef __HDM_DRAIN_H__
#define __HDM_DRAIN_H__

#include <stdint.h>
#include <stdio.h>

#include "device/clst_trace.h"

typedef struct hdm_drain hdm_drain_t;

/* The shared timer runs at the PLD clock. Ticks -> ns is a multiply by this;
 * it is the same 2.5 ns the traffic generator's cycle counters use. */
#define HDM_DRAIN_NS_PER_TICK 2.5

typedef struct {
    const char *bdf;        /* FPGA PF1 BDF, e.g. "0000:bd:00.1"            */
    unsigned    poll_ns;    /* idle backoff between STATUS polls; 0 -> 2000 */
    unsigned    cap_max;    /* capture-buffer beats; 0 -> counters only     */
} hdm_drain_cfg_t;

/* Cumulative per-phase beat counts since hdm_drain_start(). */
typedef struct {
    uint64_t hdm_ar, hdm_r, hdm_aw, hdm_b;
    uint64_t tgen_issue, tgen_done;
    uint64_t captured;      /* beats appended to the capture buffer         */
    uint64_t cap_lost;      /* beats dropped because the buffer was full    */
} hdm_drain_counts_t;

/* Open BAR2 and spawn the drain thread. The global run control is left
 * STOPPED: the caller decides when the shared timer starts, because that
 * choice interacts with the traffic generator's launch guard (a two-port
 * START_BOTH is refused while the trace is running — traffic_generator_axi.sv
 * :270 — so a loaded cell must launch FIRST and start the trace after).
 * Returns NULL on failure with errno set. */
hdm_drain_t *hdm_drain_start(const hdm_drain_cfg_t *cfg);

/* Join the thread, close BAR2, free. Safe on NULL. Returns 0 on success. */
int hdm_drain_stop(hdm_drain_t *d);

/* Nonzero once any MMIO access has failed; every measurement taken after
 * that point is incomplete and the caller must invalidate its cell. */
int hdm_drain_err(const hdm_drain_t *d);

/* ---- global run control (CLST 0x080, gates all three rings) ---------- */

/* RESET then START: zeroes the shared 48-bit timer, clears every ring.
 * After this the frames capture and the timer runs. */
int hdm_drain_run_start(hdm_drain_t *d);
int hdm_drain_run_stop(hdm_drain_t *d);

/* ---- HDM address-range filter (hardware, applied at push time) ------- */

/* Window in HDM DEVICE-OFFSET byte space, NOT the CXL PA — see
 * hdm_offset_delta() for how a caller discovers the mapping. @lines == 0
 * disables the filter (everything passes). Beats rejected here never enter
 * the ring, which is what lets a windowed victim survive beside a stream
 * running three orders of magnitude faster. */
int hdm_drain_filter(hdm_drain_t *d, uint64_t dev_off_byte, uint32_t lines);

/* ---- TGEN self-report frame ----------------------------------------- */

/* Draining the TGEN frame is opt-in and OFF by default. It has no address
 * filter, so under any open-loop load it both overflows and steals MMIO
 * bandwidth from the HDM drain. Turn it on only for single-engine cells. */
void hdm_drain_tgen_enable(hdm_drain_t *d, int on);

/* ---- capture window -------------------------------------------------- */

/* Arm the capture buffer: reset the fill pointer and start appending.
 *
 * There is no timestamp gate, because hdm_drain_run_start() makes one
 * unnecessary: its RESET flushes both rings, so nothing from a previous
 * window can still be sitting in them. A caller that wants several capture
 * windows on ONE unbroken timeline would need a gate — that caller does not
 * exist, and an untested gate is worse than none. */
void hdm_drain_capture_arm(hdm_drain_t *d);

/* Stop appending. The buffer stays readable until the next arm. */
void hdm_drain_capture_disarm(hdm_drain_t *d);

/* Beats currently in the capture buffer, and the buffer itself. The pointer
 * is stable for the life of the handle; read it only while disarmed. */
unsigned           hdm_drain_capture_n(const hdm_drain_t *d);
const trace_evt_t *hdm_drain_capture_buf(const hdm_drain_t *d);

void hdm_drain_counts(const hdm_drain_t *d, hdm_drain_counts_t *out);

/* Write the capture buffer as CSV (`src,phase,dir,addr,id,resp,ts_ticks,
 * ts_ns`), one beat per line, in capture order. Returns beats written. */
unsigned hdm_drain_capture_dump(const hdm_drain_t *d, FILE *f);

/* ---- pure helpers (no hardware; unit-tested) ------------------------- */

/* Solve the PA -> HDM device-offset mapping from an UNFILTERED capture of a
 * known walk.
 *
 * The HDM filter window is expressed in device-offset line space while the
 * host only knows the PA, and the offset between them is a property of the
 * platform's HDM decode that no register reports. It is discovered instead:
 * walk @walk_lines consecutive lines starting at PA line @pa_line_first, and
 * the captured AR addresses must form ONE uniform arithmetic progression
 * starting at some m. Then delta = m - pa_line_first.
 *
 * THE STRIDE IS MEASURED, NOT ASSUMED. An earlier version required one AR per
 * line walked. On this hardware that is false: a 512-line walk produces 256
 * ARs at a stride of 2 lines (measured 2026-08-19). The earlier attribution
 * to 128 B media granules was unsupported: the 2026-09-08 even/odd control
 * sees 32 ARs for 32 even lines and zero for 32 odd lines, and the monitor
 * taps aximm0 only. @out_stride describes the OBSERVED sequence, not media
 * bytes per request or whole-device coverage. See the tap rerun results in
 * doc/opened_issues/hdm_host_bias_saturation/tap_rerun_20260908.md.
 *
 * The UNIFORMITY requirement is what still makes this a verification. A ring
 * irregular drop puts a gap in the progression, a device-cache hit removes a
 * term, and a stale beat from elsewhere breaks monotonicity — all three fail,
 * rather than hand back an offset that is quietly wrong and would clip every
 * filter window for the rest of the run. Uniformity cannot detect periodic
 * losses. The current BEAT_DONE RTL can discard the next queued event even
 * without overflow, so success here is not a lossless-capture certificate.
 *
 * @out_delta is in LINES (multiply by 64 for the filter's byte address).
 * @out_ar receives the AR beats considered, @out_stride the measured stride in
 * lines (both optional). Returns 0 on success.
 */
int hdm_offset_delta(const trace_evt_t *ev, unsigned n,
                     uint64_t pa_line_first, uint64_t walk_lines,
                     long long *out_delta, unsigned *out_ar,
                     unsigned *out_stride);

/* Pair every HDM AR beat with the next R beat carrying the same AXI id and
 * write the media service time (R.ts - AR.ts) in TIMER TICKS to @out, in AR
 * order. Returns the number of pairs written (<= @out_max).
 *
 * @out_unmatched counts ARs whose R never appeared in the window: the tail of
 * the capture always has a few, and a dropped R adds more. It is reported
 * rather than hidden because a rising unmatched count is the same drop signal
 * the coverage ratio carries.
 *
 * Ids are reused, so the pairing is a scoreboard over the beat order given —
 * the caller must pass beats in timestamp order (the capture buffer already
 * is: the ring is FIFO and one device engine issues serially). */
unsigned hdm_pair_ar_r(const trace_evt_t *ev, unsigned n,
                       uint64_t *out, unsigned out_max,
                       unsigned *out_unmatched);

#endif /* __HDM_DRAIN_H__ */
