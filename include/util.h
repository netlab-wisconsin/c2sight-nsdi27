/**
 * File: include/util.h
 * Author: Peichen Guo
 *
 * COMPATIBILITY SHIM -- this header is being dissolved, do not add to it.
 *
 * util.h was a junk drawer holding four things that belong to three different
 * layers. They have moved:
 *
 *   DEBUG / DEBUGn        -> include/platform/plat_log.h   (still re-exported
 *                            below, because they are macros and cheap)
 *   virt_to_phys()        -> plat_virt_to_phys() in include/platform/plat_mem.h
 *   check_pcie_command()  -> plat_preflight() / plat_pcie_command() in
 *                            include/platform/plat_preflight.h
 *   rd16/rd32/rd64/wr*    -> include/device/avmm.h  (they are MMIO, and that
 *                            is where the "64-bit only" rule is enforced)
 *
 * The two static inlines below are kept ONLY for src/bandwidth/, which a
 * separate workstream owns and which must not be edited from here. The
 * replacements are strictly better:
 *
 *   plat_virt_to_phys()  returns uint64_t and is one implementation, not two
 *                        copies of the same pagemap read.
 *   plat_preflight()     records the COMMAND value into the run manifest and
 *                        writes its diagnostics to STDERR. check_pcie_command()
 *                        below prints its success line to STDOUT, which lands
 *                        in the middle of a sweeper's parse stream.
 *
 * DELETE THIS FILE when the bandwidth harness migrates (plan Task 4.7):
 *
 *     grep -rn '"util.h"' src/ include/ tests/
 */

#ifndef __UTIL_H__
#define __UTIL_H__

#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

#include "platform/plat_log.h"   /* DEBUG / DEBUGn now live here */

/**
 * virt_to_phys - DEPRECATED. Use plat_virt_to_phys() (platform/plat_mem.h).
 *
 * Reads /proc/self/pagemap. Requires the page to already be faulted in and
 * typically needs root. Returns 0 on error (page not present / read failure).
 */
static inline uintptr_t virt_to_phys(void *virt_addr)
{
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0)
        return 0;

    size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
    size_t virt_pfn  = (uintptr_t)virt_addr / page_size;
    off_t  offset    = (off_t)(virt_pfn * sizeof(uint64_t));

    uint64_t page_entry;
    if (pread(fd, &page_entry, sizeof(uint64_t), offset) != sizeof(uint64_t)) {
        close(fd);
        return 0;
    }
    close(fd);

    /* Bit 63: page present */
    if (!(page_entry & (1ULL << 63)))
        return 0;

    /* Bits 54:0: page frame number */
    uint64_t pfn = page_entry & ((1ULL << 55) - 1);
    return (uintptr_t)(pfn * page_size + (uintptr_t)virt_addr % page_size);
}

/**
 * check_pcie_command - DEPRECATED. Use plat_preflight() with .need_bar = 1
 * (platform/plat_preflight.h), which records the value into the manifest and
 * keeps its output off stdout.
 *
 * Returns 0 if COMMAND has MSE + BME set, -1 otherwise.
 */
static inline int check_pcie_command(const char *bdf)
{
    char path[256];
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", bdf);

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[sanity] cannot open %s: ", path);
        perror("");
        return -1;
    }

    uint16_t cmd;
    if (pread(fd, &cmd, sizeof(cmd), 0x04) != (ssize_t)sizeof(cmd)) {
        fprintf(stderr, "[sanity] failed to read COMMAND register from %s\n", path);
        close(fd);
        return -1;
    }
    close(fd);

    /* Bit 1: Memory Space Enable (MSE), Bit 2: Bus Master Enable (BME) */
    if ((cmd & 0x0006u) != 0x0006u) {
        fprintf(stderr,
            "[sanity] PCIe COMMAND = 0x%04x — MSE and/or BME not set.\n"
            "         BAR mmap and DMA will not work until you run:\n"
            "           sudo setpci -s %s COMMAND=0x006\n",
            cmd, bdf);
        return -1;
    }

    printf("[sanity] PCIe COMMAND = 0x%04x — OK (MSE + BME set)\n", cmd);
    return 0;
}

#endif /* __UTIL_H__ */
