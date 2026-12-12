/**
 * File: src/platform/plat_preflight.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of plat_preflight.h.
 *
 *   Implementation notes worth keeping:
 *
 *   1. The PMON freeze sweep walks PACKAGES, not CPUs. MSR 0x2ff0 bit 0 is a
 *      per-package uncore control, so clearing it on cpu 0 leaves socket 1
 *      still frozen -- which is precisely the half-cleared state that makes
 *      the symptom ("some counters read 0") look like a counter-encoding
 *      problem instead of a leftover shutter. plat_cpu_first_of_pkg() gives
 *      one CPU per package; both are swept, unconditionally.
 *
 *   2. Nothing here writes to stdout. The old include/util.h
 *      check_pcie_command() printed "[sanity] PCIe COMMAND = 0x0006 -- OK" on
 *      stdout, which lands in the middle of a sweeper's parse stream. All
 *      diagnostics moved to stderr, and the value itself moved into the
 *      manifest where a later audit can actually find it.
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_preflight.h"
#include "platform/plat_report.h"

/* How many packages to sweep for the uncore freeze bit. This box is 2S; a
 * package whose first CPU cannot be found is skipped, so a 1S machine costs
 * nothing. */
#define PRE_MAX_PKG 2

int plat_pcie_command(const char *bdf)
{
    char path[320];
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/config",
             (bdf && *bdf) ? bdf : PLAT_DEFAULT_BDF);

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    uint16_t cmd = 0;
    ssize_t n = pread(fd, &cmd, sizeof cmd, 0x04);
    close(fd);
    if (n != (ssize_t)sizeof cmd)
        return -1;

    return (int)cmd;
}

/* Clear the global uncore PMON freeze on every package that has it set.
 * Returns 1 if it was found set anywhere, 0 if it was clear everywhere, and
 * -1 if no package's MSR could be opened at all (so "was it frozen?" is
 * genuinely unknown rather than "no"). */
static int pmon_unfreeze_all_pkgs(void)
{
    int found_set = 0;
    int opened_any = 0;

    for (int pkg = 0; pkg < PRE_MAX_PKG; pkg++) {
        int cpu = plat_cpu_first_of_pkg(pkg);
        if (cpu < 0)
            continue;

        int fd = -1;
        if (open_msr_fd(&fd, (uint32_t)cpu) != 0 || fd < 0)
            continue;
        opened_any = 1;

        uint64_t v = read_msr(fd, PMON_GBL_CTL_FRZ_ALL_ADDR);
        if (v & PMON_GBL_CTL_FRZ_ALL_MASK) {
            found_set = 1;
            pmon_freeze_all(fd, 0);
        }
        close(fd);
    }

    return opened_any ? found_set : -1;
}

int plat_preflight(const plat_pre_cfg_t *cfg, plat_report_t *rep)
{
    plat_pre_cfg_t none = { 0 };
    if (!cfg) cfg = &none;

    int ok = 0;

    /* --- root ------------------------------------------------------- */
    int is_root = (geteuid() == 0);
    plat_report_kv_bool(rep, "root", is_root);
    if (cfg->need_root && !is_root) {
        fprintf(stderr, "[preflight] needs root (MMIO via sysfs, /dev/cpu/*/msr, "
                        "/proc/self/pagemap, mlock). Re-run under sudo.\n");
        ok = -1;
    }

    /* --- MSR device -------------------------------------------------- */
    /* open() directly rather than open_msr_fd(): that helper perror()s on
     * failure, and this probe runs unconditionally so it would print
     * "Permission denied" on every non-root dry run. Here a closed door is a
     * finding, not an error. */
    int msr_fd = open("/dev/cpu/0/msr", O_RDONLY);
    int msr_ok = (msr_fd >= 0);
    if (msr_fd >= 0) close(msr_fd);
    plat_report_kv_bool(rep, "msr", msr_ok);
    if (cfg->need_msr && !msr_ok) {
        fprintf(stderr, "[preflight] cannot open /dev/cpu/0/msr. "
                        "Try: sudo modprobe msr\n");
        ok = -1;
    }

    /* --- PCIe COMMAND ------------------------------------------------ */
    /* Recorded even when not required: it is one pread, and a run that later
     * turns out to be all zeros is diagnosed in seconds if the manifest says
     * the BAR was not armed. */
    const char *bdf = (cfg->bdf && *cfg->bdf) ? cfg->bdf : PLAT_DEFAULT_BDF;
    int cmd = plat_pcie_command(bdf);
    int bar_armed = (cmd >= 0) && ((cmd & 0x0006) == 0x0006);

    plat_report_kv(rep, "bdf", "%s", bdf);
    plat_report_kv_int(rep, "bar_command", cmd);
    plat_report_kv_bool(rep, "bar_armed", bar_armed);

    if (cfg->need_bar && !bar_armed) {
        if (cmd < 0)
            fprintf(stderr, "[preflight] cannot read PCIe COMMAND for %s "
                            "(no such device, or not root)\n", bdf);
        else
            fprintf(stderr,
                "[preflight] PCIe COMMAND = 0x%04x -- Memory-Space and/or "
                "Bus-Master not set.\n"
                "            Every MMIO access will be SILENTLY DROPPED until "
                "you run:\n"
                "              sudo setpci -s %s COMMAND=0x006\n", cmd, bdf);
        ok = -1;
    }

    /* --- uncore PMON global freeze ----------------------------------- */
    /* Never a failure. Finding it set means the PREVIOUS tool leaked it, and
     * failing this run would punish it for someone else's bug. Clear it and
     * record that it was found -- that record is the evidence that the
     * previous run's uncore numbers should be distrusted. */
    if (cfg->unfreeze_pmon) {
        int was = pmon_unfreeze_all_pkgs();
        if (was < 0) {
            plat_report_kv(rep, "pmon_frozen_on_entry", "unknown");
        } else {
            plat_report_kv_bool(rep, "pmon_frozen_on_entry", was);
            if (was)
                fprintf(stderr, "[preflight] uncore PMON global freeze (MSR "
                                "0x%x bit 0) was SET on entry -- cleared it. "
                                "A previous tool exited without cleaning up; "
                                "its uncore counters read 0.\n",
                        PMON_GBL_CTL_FRZ_ALL_ADDR);
        }
    }

    plat_report_kv_bool(rep, "preflight_ok", ok == 0);
    return ok;
}
