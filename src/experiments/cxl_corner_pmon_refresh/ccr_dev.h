/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_dev.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md
 *   sections 2, 4.1 and 9.
 *
 *   THE DEVICE HALF: six demand opcodes and three flushes, one target
 *   operation per line, with the completion actually counted.
 *
 *   ONE OP PER LINE, FROM A DCOH MISS. ds section 2 makes this a measurement
 *   constraint, not a style: a construction followed by 1024 cacheable reads
 *   of the same line measures a device-cache hit, and the matrix is about the
 *   miss. The pool is walked once per arm and never revisited inside one.
 *
 *   THE OPCODE IS THE CAFU HINT, NOT A GUESS. The mapping below is the IP
 *   user guide's, already encoded in include/device/traffic_generator.h:
 *     RdCurr      TGEN_HINT_RD_NC        read  hint 0x0
 *     RdShared    TGEN_HINT_RD_SHARED    read  hint 0x1
 *     RdOwn       TGEN_HINT_RD_OWNED     read  hint 0x2
 *     RdOwnNoData TGEN_HINT_WR_OWNED     write hint 0x1
 *     WOWrInvF    TGEN_HINT_WR_NC        write hint 0x0
 *     ItoMWr      TGEN_HINT_WR_NC_PUSH   write hint 0x2
 *   A CLST state report is NOT a wire opcode: this module records what it
 *   ASKED for, and ds section 4.1 forbids calling that a captured encoding.
 *
 *   d2h_bypass IS ALWAYS 0 HERE. Phases A through F are Host Bias, including
 *   every FD. FD is "Flush Entire DCOH Device Cache" -- a bulk command with no
 *   address -- and it is NOT Device Bias. Phase Z, the only thing that would
 *   set the bypass bit, is deliberately not implemented in this tree.
 */

#ifndef CCR_DEV_H
#define CCR_DEV_H

#include <stdint.h>

#include "ccr_plan.h"
#include "device/traffic_generator.h"

/* The CAFU hint 4-bit value for @op, and whether it is a write task. */
uint8_t ccr_dev_hint(ccr_op_t op);
int     ccr_dev_is_write(ccr_op_t op);

typedef struct {
    uint64_t      ns;        /* FPGA-side cycles converted to ns             */
    uint32_t      cycles;
    tgen_status_t status;
    int           rc;        /* driver return code, 0 = the task ran         */
    int           completed; /* 1 when status == SUCCESS                     */
} ccr_dev_res_t;

/*
 * One target operation at @pa.
 *
 * Reads go through tgen_run_read_timed (one 64 B read, FPGA-timed). Writes go
 * through tgen_run_write_fence_timed: a single 64 B full-line write followed
 * by a Write-Barrier, which is the only way to time when the write is ORDERED
 * rather than merely committed. The barrier's own cost is a ~30 ns instrument
 * constant on these paths (measured, log/wowrinvf_breakdown/v1_20260903) and
 * is reported separately -- ds section 5.1 forbids subtracting one fixed
 * barrier constant from every write.
 *
 * @target_hdm must be 1 for any PA inside the device HDM range and 0 for host
 * DRAM. Getting it wrong wedges the DCOH MSHR past every software reset.
 */
int ccr_dev_op(tgen_handle_t *h, ccr_op_t op, uint64_t pa, int target_hdm,
               uint64_t pattern, ccr_dev_res_t *out);

/* The write-barrier alone, for the instrument constant. */
int ccr_dev_barrier(tgen_handle_t *h, ccr_dev_res_t *out);

/* One flush command. CCR_FL_LINE takes @pa and @target_hdm; the two bulk
 * flushes are addressless and REQUIRE address 0 / target_hdm 0 -- passing an
 * address there is how a bulk command silently becomes an addressed one. */
int ccr_dev_flush(tgen_handle_t *h, ccr_flush_t f, uint64_t pa, int target_hdm,
                  ccr_dev_res_t *out);

/*
 * Seed the DEVICE cache into a requested state over @pa[0..n-1].
 *   S -> RdShared fill, E -> RdOwn read fill, M -> owned write fill, I -> none.
 * Returns the number of lines whose seeding command reported SUCCESS. The
 * observed state is NOT checked here: ds section 4.1 says an unobservable
 * device state is written `state_observed=unavailable` and the conclusion is
 * limited to the seed hint.
 */
int ccr_dev_seed_state(tgen_handle_t *h, ccr_state_t st, const uint64_t *pa,
                       int n, int target_hdm);

#endif /* CCR_DEV_H */
