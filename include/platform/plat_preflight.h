/**
 * File: include/platform/plat_preflight.h
 * Author: Peichen Guo
 * Description:
 *   Turn the run traps into checks a run performs on itself.
 *
 *   WHY this exists. These are environment conditions
 *   that do not make a run fail -- they make it produce plausible, wrong
 *   numbers:
 *
 *     * PCIe COMMAND without Memory-Space + Bus-Master: every MMIO access is
 *       silently dropped, so every device corner reports rc=1 median=0. A
 *       PCIe reset clears this bit back to 0, so it re-breaks on its own.
 *     * The global uncore PMON freeze bit (MSR 0x2ff0 bit 0) left set by a
 *       previous tool that exited without cleaning up: every programmable
 *       uncore counter reads 0, in THIS process, for a reason created by a
 *       process that already exited.
 *
 *   Both were diagnosed the expensive way, more than once. A check that runs
 *   before the measurement and lands its result in the manifest converts them
 *   from tribal knowledge into a property of the artifact.
 *
 *   THE PMON FREEZE BIT IS CLEARED, NOT JUST REPORTED. Finding it set means
 *   the previous tool did not clean up; refusing to run would only punish this
 *   run for someone else's bug. So preflight clears it on both sockets and
 *   records pmon_frozen_on_entry: true, which is the evidence that the
 *   previous run's uncore numbers should be distrusted.
 *
 *   WHAT IS DELIBERATELY NOT HERE: the RTL TIMESTAMP read-back. That needs the
 *   BAR mapped, which is the device layer's job (include/device/avmm.h), and
 *   L0 must never depend on L1. A device-side experiment records it itself --
 *   see tgen_read_timestamp() and the identity block in
 *   src/experiments/cacheline_latency/. The PCIe COMMAND check stays here
 *   because it is a plain config-space pread through sysfs and needs no BAR.
 */

#ifndef __PLAT_PREFLIGHT_H__
#define __PLAT_PREFLIGHT_H__

#include "platform/plat_report.h"

/* The default device on this rig. A NULL cfg->bdf means this. */
#define PLAT_DEFAULT_BDF "0000:bd:00.1"

typedef struct {
    int         need_root;      /* geteuid() == 0, else fail                  */
    int         need_msr;       /* /dev/cpu/0/msr must open, else fail        */
    int         need_bar;       /* PCIe COMMAND & 0x006 == 0x006, else fail   */
    const char *bdf;            /* NULL -> PLAT_DEFAULT_BDF                   */
    int         unfreeze_pmon;  /* 1 -> clear MSR 0x2ff0 bit 0 on both sockets
                                 *      if set, and record that it was found  */
} plat_pre_cfg_t;

/*
 * Run the checks @cfg asks for and record every result into @rep's manifest.
 *
 * Returns 0 when every REQUESTED check passed, -1 otherwise. A check that was
 * not requested is still recorded when it can be observed cheaply (the BAR
 * COMMAND value, for instance), because a manifest that says what the machine
 * looked like is worth more than one that says only what was demanded.
 *
 * Manifest keys written:
 *
 *   root                    bool   running as uid 0
 *   msr                     bool   /dev/cpu/0/msr opened
 *   bar_command             int    the raw 16-bit COMMAND value, or -1 if it
 *                                  could not be read (BARE int, so a plot can
 *                                  test it numerically)
 *   bar_armed               bool   (bar_command & 0x006) == 0x006
 *   pmon_frozen_on_entry    bool   the global freeze bit was already set --
 *                                  i.e. a previous tool leaked it
 *   preflight_ok            bool   the return value, so the artifact records
 *                                  its own verdict
 *
 * @rep may be NULL: the checks still run and the return value still means the
 * same thing, nothing is recorded. Diagnostics go to STDERR only -- stdout is
 * the machine-readable surface and preflight must never write to it.
 *
 * DRY-RUN CALLERS: this function has no dry-run mode of its own. exp_init()
 * implements --dry-run by calling it and ignoring the verdict, so a non-root
 * `make check` smoke still records what it found. See include/exp.h.
 */
int plat_preflight(const plat_pre_cfg_t *cfg, plat_report_t *rep);

/*
 * Read the 16-bit PCIe COMMAND register (config space offset 0x04) for @bdf.
 *
 * Returns the value (0..0xFFFF), or -1 if the config file could not be read.
 * Exposed separately because a tool that mmaps the BAR wants to check this
 * BEFORE mapping, and because the old include/util.h check_pcie_command()
 * printed to stdout -- which is exactly what this replaces.
 */
int plat_pcie_command(const char *bdf);

#endif /* __PLAT_PREFLIGHT_H__ */
