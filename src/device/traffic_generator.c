/**
 * File: src/device/traffic_generator.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2025-10-21
 * Description:
 *   Host driver for the FPGA traffic-generator slave.
 *   Implements the API declared in include/traffic_generator.h.
 *
 *   All register accesses use 64-bit (avmm_mem_read64 / avmm_mem_write64).
 *   Every register in the traffic generator is 64-bit and 8-byte aligned;
 *   32-bit accesses to 4-byte-offset addresses would have byteenable=0xF0,
 *   masking out bit[0] of readdata and silently dropping writes.
 */

#include <stdio.h>
#include <stdlib.h>   /* atexit — the manual-pressure owner-death guard */
#include <string.h>
#include <errno.h>
#include <signal.h>   /* sigaction — same guard, see pressure_guard_arm() */
#include <unistd.h>
#include <fcntl.h>
#include <time.h>

#include "device/traffic_generator.h"
#include "platform/plat_log.h"

/* ---- helpers ------------------------------------------------------------ */

static int reg_rd64(tgen_handle_t *h, uint32_t off, uint64_t *val)
{
    return avmm_mem_read64(&h->mem, (off_t)off, val);
}

static int reg_wr64(tgen_handle_t *h, uint32_t off, uint64_t val)
{
    return avmm_mem_write64(&h->mem, (off_t)off, val);
}

/* ---- lifecycle ---------------------------------------------------------- */

int tgen_open(tgen_handle_t *h, const char *bdf)
{
    memset(h, 0, sizeof(*h));
    if (bdf) {
        strncpy(h->bdf, bdf, sizeof(h->bdf) - 1);
        h->bdf[sizeof(h->bdf) - 1] = '\0';
    }
    return avmm_mem_open(&h->mem, bdf, TGEN_BAR_IDX, /*writable=*/1);
}

void tgen_close(tgen_handle_t *h)
{
    avmm_mem_close(&h->mem);
}

/* ---- mode --------------------------------------------------------------- */

int tgen_set_mode(tgen_handle_t *h, uint32_t mode)
{
    if (reg_wr64(h, TGEN_MODE_REG, (uint64_t)mode)) {
        fprintf(stderr, "tgen_set_mode: failed to write TGEN_MODE_REG: %s\n",
                strerror(errno));
        return -1;
    }
    return 0;
}

/* Pure, and non-static, so tests/unit pins the DRIVER'S arithmetic instead of
 * a copy of it. The contract is in the header. */
uint64_t tgen_rate_inc_from_mops(double mops)
{
    double v;

    /* inc = rate * 2^24 / PLD_CLK. Rounded, not truncated: the resolution is
     * ~24 ops/s, so truncation would bias every programmed cap low by up to
     * one LSB and a sweep would read as systematically under-delivering.
     * Written as !(> 0.0) so a NaN lands on "unpaced" rather than falling
     * through into the arithmetic. */
    if (!(mops > 0.0))
        return 0;

    v = (mops * 1e6) * (double)(1u << TGEN_RATE_FRAC_BITS) / TGEN_PLD_CLK_HZ;
    if (v < 1.0) v = 1.0;                   /* never round a nonzero cap to
                                             * "unpaced" */
    if (v > (double)UINT32_MAX) v = (double)UINT32_MAX;
    return (uint64_t)(v + 0.5);
}

int tgen_set_rate_mops(tgen_handle_t *h, double mops)
{
    if (reg_wr64(h, TGEN_RATE_REG, tgen_rate_inc_from_mops(mops))) {
        fprintf(stderr, "tgen_set_rate_mops: failed to write TGEN_RATE_REG: %s\n",
                strerror(errno));
        return -1;
    }
    return 0;
}

int tgen_cmd(tgen_handle_t *h, tgen_cmd_kind_t kind)
{
    if (reg_wr64(h, TGEN_CMD_REG, (uint64_t)kind)) {
        fprintf(stderr, "tgen_cmd: failed to write TGEN_CMD_REG (kind=%d): %s\n",
                (int)kind, strerror(errno));
        return -1;
    }
    return 0;
}

/* ---- reset / ready ------------------------------------------------------ */

int tgen_reset(tgen_handle_t *h)
{
    uint64_t axi;
    int rc;

    if ((rc = reg_wr64(h, TGEN_SOFT_RESET, 1ull))) {
        fprintf(stderr, "tgen_reset: failed to write SOFT_RESET: %s\n",
                strerror(errno));
        return -1;
    }
    /* drain in-flight AXI responses before the caller re-launches */
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += 3;

    do {
        rc = reg_rd64(h, TGEN_DBG_AXI_CHAN, &axi);
        if (rc) {
            fprintf(stderr, "tgen_reset: failed to read DBG_AXI_CHAN: %s\n",
                    strerror(errno));
            return -1;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
            fprintf(stderr, "tgen_reset: timeout waiting for AXI drain "
                    "(axi=0x%016llx) — FSM may be broken, continuing\n",
                    (unsigned long long)axi);
            break;
        }
    } while (axi & ((1ull << 5) | (1ull << 35)));  /* bvalid | rvalid */
    DEBUG("[tgen_reset:dbg] FSM reset, AXI drained\n");
    return 0;
}

/* Walk PCIe extended capabilities on an open config handle to find the
 * PCIe DVSEC for CXL Devices (vendor=0x1e98 ID=0x0000). Returns the cap
 * offset, or 0 if not found / on I/O error. */
static uint32_t find_cxl_dvsec(struct avmm_cfg *c)
{
    uint32_t off = 0x100;
    uint32_t guard = 0;
    while (off >= 0x100 && off + 4 <= 0x1000 && guard++ < 64) {
        uint32_t hdr = 0;
        if (avmm_cfg_read32(c, off, &hdr) != 0) return 0;
        uint16_t cap_id = (uint16_t)(hdr & 0xFFFF);
        uint16_t next   = (uint16_t)((hdr >> 20) & 0xFFF);
        if (cap_id == 0xFFFF || (cap_id == 0 && next == 0)) return 0;

        if (cap_id == 0x0023 /* DVSEC */) {
            uint32_t hdr1 = 0, hdr2 = 0;
            if (avmm_cfg_read32(c, off + 0x04, &hdr1) == 0 &&
                avmm_cfg_read32(c, off + 0x08, &hdr2) == 0) {
                uint16_t vid = hdr1 & 0xFFFF;
                uint16_t did = hdr2 & 0xFFFF;
                if (vid == 0x1e98 && did == 0x0000) return off;
            }
        }

        if (next == 0 || next == off) return 0;
        off = next;
    }
    return 0;
}

/* Restore PCI COMMAND bits via RMW. We've observed that on this IP, the
 * CXL Reset clears MSE/BME on PF1 (the AVMM-facing function), so MMIO
 * reads to the CAFU's BAR2 return all-FF until COMMAND is re-armed.
 * The user guide claims no config registers are reset, but empirically
 * COMMAND is — restore it. The upper 16 bits of the dword at PCI offset
 * 0x04 are the Status register, which is mostly RW1C: writing 0s does
 * NOT clear set bits, so the RMW write-back is safe. */
static void tgen_restore_pci_command(struct avmm_cfg *c, const char *bdf,
                                     uint16_t cmd_bits)
{
    uint32_t dword = 0;
    if (avmm_cfg_read32(c, 0x04, &dword) != 0) {
        fprintf(stderr, "[tgen_cxl_reset] read PCI Cmd on %s failed: %s\n",
                bdf, strerror(errno));
        return;
    }
    uint16_t cur = (uint16_t)(dword & 0xFFFFu);
    uint16_t new_cmd = (uint16_t)(cur | cmd_bits);
    if (new_cmd == cur) {
        DEBUG("[tgen_cxl_reset] %s COMMAND=0x%04x already has 0x%04x — "
              "no restore needed\n", bdf, cur, cmd_bits);
        return;
    }
    uint32_t wr = (dword & 0xFFFF0000u) | (uint32_t)new_cmd;
    if (avmm_cfg_write32(c, 0x04, wr) != 0) {
        fprintf(stderr, "[tgen_cxl_reset] write PCI Cmd on %s failed: %s\n",
                bdf, strerror(errno));
        return;
    }
    DEBUG("[tgen_cxl_reset] %s COMMAND restored: 0x%04x -> 0x%04x\n",
          bdf, cur, new_cmd);
}

int tgen_cxl_reset(tgen_handle_t *h, uint32_t timeout_ms)
{
    if (!h || !h->bdf[0]) return -3;

    /* Derive PF0 BDF from the driven BDF (last char after '.' -> '0'). */
    char pf0[64];
    size_t n = strnlen(h->bdf, sizeof(pf0) - 1);
    memcpy(pf0, h->bdf, n);
    pf0[n] = '\0';
    if (n >= 2 && pf0[n - 2] == '.') pf0[n - 1] = '0';

    struct avmm_cfg cfg;
    if (avmm_cfg_open(&cfg, pf0, /*writable=*/1) != 0) {
        fprintf(stderr, "[tgen_cxl_reset] open(%s) writable failed: %s\n",
                pf0, strerror(errno));
        return -3;
    }

    uint32_t dvsec = find_cxl_dvsec(&cfg);
    if (dvsec == 0) {
        fprintf(stderr,
                "[tgen_cxl_reset] PCIe DVSEC for CXL Devices "
                "(vid=0x1e98 did=0x0000) not found on %s\n", pf0);
        avmm_cfg_close(&cfg);
        return -3;
    }

    /* Per cafu_csr0_cfg_pkg.sv (DVSEC_FBCTRL2_STATUS2_CR_ADDR = 12'hF10)
     * the IP packs the reset register at DVSEC+0x10 as
     *   bits[15:0]  = CXL Control 2 (RW)  — bit 2 = Initiate CXL Reset
     *   bits[31:16] = CXL Status  2 (RO)  — bit 1 = Reset Complete,
     *                                       bit 2 = Reset Error,
     *                                       bit 15 = PMComplete
     * Set bit 2 of Control 2 via 32-bit RMW; Status 2 bits are RO so
     * writing them back is harmless. */
    uint32_t dword = 0;
    if (avmm_cfg_read32(&cfg, dvsec + 0x10, &dword) != 0) goto err_io;
    uint16_t ctrl2  = (uint16_t)(dword & 0xFFFF);
    uint16_t sta2   = (uint16_t)((dword >> 16) & 0xFFFF);
    uint16_t ctrl2_set = ctrl2 | (1u << 2);
    uint32_t wr = ((uint32_t)sta2 << 16) | (uint32_t)ctrl2_set;
    DEBUG("[tgen_cxl_reset] DVSEC@0x%03x +0x10: ctrl2 0x%04x -> 0x%04x "
          "(sta2 was 0x%04x), asserting Initiate CXL Reset\n",
          dvsec, ctrl2, ctrl2_set, sta2);
    if (avmm_cfg_write32(&cfg, dvsec + 0x10, wr) != 0) goto err_io;

    /* Poll Status 2 (upper 16 bits of dword at +0x10) for Reset Complete
     * (bit 1) or Reset Error (bit 2). */
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int rc = -2;
    for (;;) {
        if (avmm_cfg_read32(&cfg, dvsec + 0x10, &dword) != 0) goto err_io;
        sta2 = (uint16_t)((dword >> 16) & 0xFFFF);
        if (sta2 & (1u << 2)) {
            fprintf(stderr,
                    "[tgen_cxl_reset] DVSEC Status 2 = 0x%04x: Reset ERROR\n",
                    sta2);
            rc = -1;
            break;
        }
        if (sta2 & (1u << 1)) {
            DEBUG("[tgen_cxl_reset] DVSEC Status 2 = 0x%04x: "
                  "Reset Complete\n", sta2);
            rc = 0;
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t0.tv_sec) * 1000 +
                       (now.tv_nsec - t0.tv_nsec) / 1000000;
        if ((uint32_t)elapsed >= timeout_ms) {
            fprintf(stderr,
                    "[tgen_cxl_reset] timeout after %ldms — "
                    "DVSEC Status 2 = 0x%04x (no Complete, no Error)\n",
                    elapsed, sta2);
            rc = -2;
            break;
        }
        usleep(1000);  /* 1 ms */
    }

    /* Clear Initiate CXL Reset so the IP doesn't re-trigger on the next
     * config write. Re-read so Status 2 (RO) is current. */
    if (avmm_cfg_read32(&cfg, dvsec + 0x10, &dword) == 0) {
        ctrl2 = (uint16_t)(dword & 0xFFFF) & ~(1u << 2);
        sta2  = (uint16_t)((dword >> 16) & 0xFFFF);
        wr = ((uint32_t)sta2 << 16) | (uint32_t)ctrl2;
        (void)avmm_cfg_write32(&cfg, dvsec + 0x10, wr);
    }

    /* On Reset Complete, re-arm PCI COMMAND (MSE | BME) on BOTH the
     * function we drove (typically PF1) and the function we wrote the
     * DVSEC to (PF0). Without this, BAR2 MMIO reads return all-FF and
     * the matrix sees DECERRs on every subsequent task. */
    if (rc == 0) {
        tgen_restore_pci_command(&cfg, pf0, /*MSE|BME=*/0x06);

        struct avmm_cfg cfg1;
        if (strcmp(h->bdf, pf0) != 0) {
            if (avmm_cfg_open(&cfg1, h->bdf, /*writable=*/1) == 0) {
                tgen_restore_pci_command(&cfg1, h->bdf, 0x06);
                avmm_cfg_close(&cfg1);
            } else {
                fprintf(stderr,
                        "[tgen_cxl_reset] open(%s) for COMMAND restore "
                        "failed: %s\n", h->bdf, strerror(errno));
            }
        }

        /* Give the device a moment to settle after re-arming COMMAND. */
        usleep(10 * 1000);  /* 10 ms */
    }

    avmm_cfg_close(&cfg);
    return rc;

err_io:
    fprintf(stderr, "[tgen_cxl_reset] config-space I/O failed: %s\n",
            strerror(errno));
    avmm_cfg_close(&cfg);
    return -3;
}

/* Write a single character (default '1\n') to a sysfs path. Returns 0 on
 * success, errno value on failure. */
static int sysfs_write_1(const char *path)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return errno;
    ssize_t w = write(fd, "1\n", 2);
    int err = (w == 2) ? 0 : (errno ? errno : EIO);
    close(fd);
    return err;
}

int tgen_pci_reset(tgen_handle_t *h, int pf0)
{
    if (!h || !h->bdf[0]) return -1;

    /* Pick target BDF: PF0 sibling or the driven function. */
    char target[64];
    size_t n = strnlen(h->bdf, sizeof(target) - 1);
    memcpy(target, h->bdf, n);
    target[n] = '\0';
    if (pf0 && n >= 2 && target[n - 2] == '.') target[n - 1] = '0';

    /* Drop our BAR2 mmap before doing anything — both the reset path and
     * the remove/rescan path invalidate resource mappings, and a stale
     * mapping post-reset can return all-FF or fault on access. */
    avmm_mem_close(&h->mem);

    /* Path 1: kernel-provided reset endpoint. Picks FLR / PM reset /
     * bridge SBR based on what the device advertises. May not exist
     * (the file is omitted when the kernel determined no reset method
     * is usable — e.g. no FLR, no PM reset, no parent bridge to drive
     * SBR through). */
    char rpath[256];
    snprintf(rpath, sizeof(rpath), "/sys/bus/pci/devices/%s/reset", target);
    DEBUG("[tgen_pci_reset] trying %s ...\n", rpath);
    int err = sysfs_write_1(rpath);
    if (err == 0) {
        DEBUG("[tgen_pci_reset] kernel reset issued on %s\n", target);
        goto remap;
    }
    if (err != ENOENT) {
        /* The file existed but the write failed (EBUSY = driver refusing,
         * EINVAL = no usable method despite file presence, EACCES = not
         * root). Fall through to remove/rescan as a softer fallback. */
        fprintf(stderr, "[tgen_pci_reset] write to %s failed: %s — "
                "falling back to remove+rescan\n",
                rpath, strerror(err));
    } else {
        DEBUG("[tgen_pci_reset] %s does not exist — kernel exposes no "
              "reset method for this device; falling back to "
              "remove+rescan\n", rpath);
    }

    /* Path 2: remove the device, then rescan the bus. This does NOT reset
     * IP internal state, but does force kernel re-enumeration: the driver
     * is unbound, PCI resources are freed, BARs are re-programmed, and
     * any kernel-side stale state is cleared. Worth a shot when /sys
     * reset is unavailable; if the IP itself is wedged, this won't
     * unstick it and only a power cycle will. */
    char rmpath[256], rescanpath[64];
    snprintf(rmpath, sizeof(rmpath),
             "/sys/bus/pci/devices/%s/remove", target);
    snprintf(rescanpath, sizeof(rescanpath), "/sys/bus/pci/rescan");

    DEBUG("[tgen_pci_reset] writing 1 to %s ...\n", rmpath);
    err = sysfs_write_1(rmpath);
    if (err != 0) {
        fprintf(stderr, "[tgen_pci_reset] remove(%s) failed: %s\n",
                rmpath, strerror(err));
        /* Best-effort: still try to reopen BAR2 so the caller's handle
         * isn't permanently broken. */
        (void)avmm_mem_open(&h->mem, h->bdf, TGEN_BAR_IDX, /*writable=*/1);
        errno = err;
        return -1;
    }

    /* Sleep so the kernel completes the teardown before we rescan. */
    usleep(200 * 1000);    /* 200 ms */

    DEBUG("[tgen_pci_reset] writing 1 to %s ...\n", rescanpath);
    err = sysfs_write_1(rescanpath);
    if (err != 0) {
        fprintf(stderr, "[tgen_pci_reset] rescan failed: %s — "
                "device will not reappear without manual rescan\n",
                strerror(err));
        errno = err;
        return -1;
    }

    /* Give the kernel a moment to re-enumerate. */
    usleep(500 * 1000);    /* 500 ms */

remap:
    if (avmm_mem_open(&h->mem, h->bdf, TGEN_BAR_IDX, /*writable=*/1) != 0) {
        fprintf(stderr, "[tgen_pci_reset] reset path completed but BAR2 "
                "reopen on %s failed: %s\n", h->bdf, strerror(errno));
        return -2;
    }

    DEBUG("[tgen_pci_reset] reset/rescan complete; BAR2 reopened on %s\n",
          h->bdf);
    return 0;
}

/* Walk the standard (legacy) PCI capability list looking for a specific
 * cap ID. cap_ptr lives at the byte at offset 0x34; subsequent caps form
 * a singly-linked list via the "next" byte at +0x01 of each cap header.
 *
 * Returns the byte offset of the matching capability, or 0 if not found
 * / on I/O error. Bottom 2 bits of next-pointers are reserved-zero per
 * spec, so we mask them off before chasing.
 *
 * Used by tgen_pcie_reset to locate the PCIe Express Cap (ID 0x10) and
 * the PCI Power Management Cap (ID 0x01) without hard-coding offsets.
 * Both caps live in the standard 0x00..0xFF window; the extended-cap
 * list at 0x100 is walked by find_cxl_dvsec() instead. */
static uint32_t find_std_cap(struct avmm_cfg *c, uint8_t want_id)
{
    uint32_t hdr;
    if (avmm_cfg_read32(c, 0x34, &hdr) != 0) return 0;
    uint8_t off = (uint8_t)(hdr & 0xFF) & 0xFCu;  /* bottom 2 bits reserved */

    uint32_t guard = 0;
    while (off != 0 && guard++ < 48) {
        if (avmm_cfg_read32(c, off, &hdr) != 0) return 0;
        uint8_t cap_id = (uint8_t)(hdr & 0xFF);
        uint8_t next   = (uint8_t)((hdr >> 8) & 0xFF);
        if (cap_id == want_id) return off;
        if (next == off || next == 0) return 0;
        off = next & 0xFCu;
    }
    return 0;
}

/* Save / restore the standard Type-0 config-space registers that an FLR
 * resets per PCIe spec. We restore in this order:
 *   BARs → CacheLine/Latency/IRQ → COMMAND
 * COMMAND last so MSE/BME aren't asserted until the BARs are valid; if
 * the device sees an MMIO access while BARs are zero, it would generate
 * an UnsupportedRequest. */
struct tgen_pci_cfg_save {
    uint32_t cmd_sts;       /* +0x04 */
    uint32_t cls_lat;       /* +0x0C (CacheLine, Latency, HdrType, BIST) */
    uint32_t bar[6];        /* +0x10..+0x24 */
    uint32_t irq_pin;       /* +0x3C (IRQ Line/Pin, Min_Gnt, Max_Lat) */
};

static int tgen_pci_cfg_save(struct avmm_cfg *c, struct tgen_pci_cfg_save *s)
{
    if (avmm_cfg_read32(c, 0x04, &s->cmd_sts) != 0) return -1;
    if (avmm_cfg_read32(c, 0x0C, &s->cls_lat) != 0) return -1;
    for (int i = 0; i < 6; i++)
        if (avmm_cfg_read32(c, 0x10 + i * 4u, &s->bar[i]) != 0) return -1;
    if (avmm_cfg_read32(c, 0x3C, &s->irq_pin) != 0) return -1;
    return 0;
}

static void tgen_pci_cfg_restore(struct avmm_cfg *c,
                                 const struct tgen_pci_cfg_save *s)
{
    /* BARs first */
    for (int i = 0; i < 6; i++)
        (void)avmm_cfg_write32(c, 0x10 + i * 4u, s->bar[i]);
    /* Cache line / latency / IRQ */
    (void)avmm_cfg_write32(c, 0x0C, s->cls_lat);
    (void)avmm_cfg_write32(c, 0x3C, s->irq_pin);
    /* COMMAND last. Upper 16 bits are the Status register, mostly RW1C;
     * writing the read-back value would clear any sticky bits — but
     * those were already there before the reset and the caller likely
     * wants them cleared, so writing back is fine. */
    (void)avmm_cfg_write32(c, 0x04, s->cmd_sts);
}

int tgen_pcie_reset(tgen_handle_t *h, uint32_t timeout_ms)
{
    if (!h || !h->bdf[0]) return -3;

    struct avmm_cfg cfg;
    if (avmm_cfg_open(&cfg, h->bdf, /*writable=*/1) != 0) {
        fprintf(stderr, "[tgen_pcie_reset] open(%s) writable failed: %s\n",
                h->bdf, strerror(errno));
        return -3;
    }

    /* 1. Locate PCIe Express Cap (ID=0x10). Required for FLR. */
    uint32_t pcie_cap = find_std_cap(&cfg, 0x10);
    if (pcie_cap == 0) {
        fprintf(stderr, "[tgen_pcie_reset] PCIe Express Cap not found on %s\n",
                h->bdf);
        avmm_cfg_close(&cfg);
        return -3;
    }

    /* 2. Probe DevCap[28] (FLR Capability) and PM Cap PMC[3] (NoSoftRst). */
    uint32_t devcap = 0;
    if (avmm_cfg_read32(&cfg, pcie_cap + 0x04, &devcap) != 0) {
        avmm_cfg_close(&cfg);
        return -3;
    }
    int flr_ok = (int)((devcap >> 28) & 1);

    uint32_t pm_cap = find_std_cap(&cfg, 0x01);
    int pm_ok = 0;
    if (pm_cap != 0) {
        /* NoSoftReset is bit 3 of PMCSR (Power Management Control/Status
         * Register), not of PMC. PMCSR lives at pm_cap + 0x04, lower
         * 16 bits of that dword. A PM D3hot->D0 transition causes a
         * soft reset of the function only when NoSoftReset is CLEAR.
         * (Easy to confuse with PMC bit 3, which is the deprecated
         * PME-Clock indicator and unrelated to reset behaviour.) */
        uint32_t pmcsr_dw = 0;
        if (avmm_cfg_read32(&cfg, pm_cap + 0x04, &pmcsr_dw) == 0) {
            uint16_t pmcsr = (uint16_t)(pmcsr_dw & 0xFFFFu);
            pm_ok = !((pmcsr >> 3) & 1);
        }
    }

    DEBUG("[tgen_pcie_reset] %s: pcie_cap=0x%02x flr=%d  pm_cap=0x%02x pm_ok=%d\n",
          h->bdf, pcie_cap, flr_ok, pm_cap, pm_ok);

    if (!flr_ok && !pm_ok) {
        fprintf(stderr, "[tgen_pcie_reset] %s: device advertises neither "
                "FLR (DevCap[28]=0) nor PM Reset (NoSoftRst=1). "
                "No standard PCIe reset method available — try "
                "tgen_cxl_reset() or tgen_pci_reset() instead.\n",
                h->bdf);
        avmm_cfg_close(&cfg);
        return -1;
    }

    /* 3. Save the Type-0 config registers that any of these resets will
     *    clobber. Drop our BAR mmap before issuing the reset because
     *    Linux can change the BAR's virtual mapping after the device
     *    re-decodes addresses. */
    struct tgen_pci_cfg_save save;
    if (tgen_pci_cfg_save(&cfg, &save) != 0) {
        avmm_cfg_close(&cfg);
        return -3;
    }
    avmm_mem_close(&h->mem);

    int rc = -1;
    int chosen_path = 0;  /* 1=FLR  2=PM */

    /* 4. Try FLR first. Per PCIe Base 6.0 §6.6.2:
     *    - Initiate FLR by writing DevCtl[15]=1.
     *    - The function must complete the reset within 100 ms after the
     *      write completes, and may then "appear ready" for a further
     *      delay up to 1 s. We poll DevSta[5] (TransactionPending) which
     *      is supposed to clear once the function is back.
     *    - DevSta in the upper 16 bits is RW1C, so we write zeros there
     *      to avoid accidentally clearing any sticky DevSta bits. */
    if (flr_ok) {
        uint32_t devctl_sts = 0;
        if (avmm_cfg_read32(&cfg, pcie_cap + 0x08, &devctl_sts) == 0) {
            uint16_t devctl = (uint16_t)(devctl_sts & 0xFFFFu);
            uint32_t wr = (uint32_t)(devctl | (1u << 15));  /* upper 16 = 0 */
            DEBUG("[tgen_pcie_reset] FLR: writing DevCtl 0x%04x -> 0x%04x "
                  "(set bit 15 Initiate FLR)\n",
                  devctl, (uint16_t)(wr & 0xFFFFu));
            if (avmm_cfg_write32(&cfg, pcie_cap + 0x08, wr) == 0) {
                /* PCIe spec mandates >=100ms before re-accessing the
                 * function. Wait that minimum unconditionally, then poll
                 * TransactionPending up to @timeout_ms. */
                usleep(100 * 1000);

                struct timespec t0, now;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                rc = 0;
                for (;;) {
                    if (avmm_cfg_read32(&cfg, pcie_cap + 0x08, &devctl_sts) != 0)
                        break;
                    uint16_t devsts = (uint16_t)((devctl_sts >> 16) & 0xFFFFu);
                    if (!((devsts >> 5) & 1)) break;  /* TransPend cleared */

                    clock_gettime(CLOCK_MONOTONIC, &now);
                    long elapsed = (now.tv_sec - t0.tv_sec) * 1000 +
                                   (now.tv_nsec - t0.tv_nsec) / 1000000;
                    if ((uint32_t)elapsed >= timeout_ms) {
                        fprintf(stderr, "[tgen_pcie_reset] FLR: TransPend "
                                "still set after %ldms — continuing anyway\n",
                                elapsed);
                        break;
                    }
                    usleep(10 * 1000);
                }
                chosen_path = 1;
            } else {
                fprintf(stderr, "[tgen_pcie_reset] FLR: DevCtl write failed: "
                        "%s\n", strerror(errno));
            }
        }
    }

    /* 5. If FLR was not advertised, try PM Reset (D3hot→D0).
     *    PMCSR PowerState is bits[1:0] of the dword at pm_cap + 0x04. */
    if (chosen_path == 0 && pm_ok) {
        uint32_t pmcsr = 0;
        if (avmm_cfg_read32(&cfg, pm_cap + 0x04, &pmcsr) == 0) {
            uint32_t pmcsr_d3 = (pmcsr & ~0x3u) | 0x3u;
            DEBUG("[tgen_pcie_reset] PM Reset: PMCSR 0x%08x -> 0x%08x (→D3hot)\n",
                  pmcsr, pmcsr_d3);
            (void)avmm_cfg_write32(&cfg, pm_cap + 0x04, pmcsr_d3);
            usleep(10 * 1000);  /* T_d3hot = 10ms minimum per PCI PM spec */

            uint32_t pmcsr_d0 = pmcsr & ~0x3u;
            DEBUG("[tgen_pcie_reset] PM Reset: PMCSR -> 0x%08x (→D0)\n",
                  pmcsr_d0);
            (void)avmm_cfg_write32(&cfg, pm_cap + 0x04, pmcsr_d0);
            usleep(100 * 1000); /* T_recover = 100ms */
            rc = 0;
            chosen_path = 2;
        }
    }

    /* 6. Restore Type-0 config (BARs, COMMAND, ...). */
    if (chosen_path != 0) {
        tgen_pci_cfg_restore(&cfg, &save);
        DEBUG("[tgen_pcie_reset] %s: %s completed; config restored\n",
              h->bdf, chosen_path == 1 ? "FLR" : "PM Reset");
    }

    avmm_cfg_close(&cfg);

    /* 7. Reopen BAR2 on the same BDF. */
    if (chosen_path != 0) {
        if (avmm_mem_open(&h->mem, h->bdf, TGEN_BAR_IDX, /*writable=*/1) != 0) {
            fprintf(stderr, "[tgen_pcie_reset] %s: reset path completed but "
                    "BAR2 reopen failed: %s\n", h->bdf, strerror(errno));
            return -2;
        }
        return 0;
    }

    /* Neither path executed (shouldn't reach here given the earlier
     * flr_ok/pm_ok check, but be explicit). */
    return rc;
}

/* Forward declarations — defined later, but tgen_check_ready needs them on
 * the timeout path so a wedged IP produces actionable state instead of an
 * infinite loop. */
static void tgen_dump_debug_regs(tgen_handle_t *h, const char *tag);
static void tgen_dump_pf_pair_snapshot(const char *bdf);

int tgen_check_ready(tgen_handle_t *h)
{
    uint64_t val = 0;
    int rc;

    /* A healthy IP brings DEVICE_READY high within a few clocks of soft_reset.
     * Bound the poll so a wedged IP — e.g. one stuck on a hung AXI request
     * that no reset can clear — surfaces as an error here instead of locking
     * the caller in an infinite loop. 1 s is many orders of magnitude beyond
     * the expected latency. */
    struct timespec t_start, t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    for (;;) {
        rc = reg_rd64(h, TGEN_DEVICE_READY, &val);
        if (rc) {
            fprintf(stderr, "tgen_check_ready: failed to read DEVICE_READY: %s\n",
                    strerror(errno));
            return -1;
        }
        if (val & 0x1) break;

        clock_gettime(CLOCK_MONOTONIC, &t_now);
        long elapsed_ms = (t_now.tv_sec - t_start.tv_sec) * 1000 +
                          (t_now.tv_nsec - t_start.tv_nsec) / 1000000;
        if (elapsed_ms >= 1000) {
            fprintf(stderr,
                "tgen_check_ready: timeout after %ldms — DEVICE_READY stayed 0 "
                "(last read 0x%016llx). The IP is wedged; soft_reset did not "
                "return the FSM to IDLE. Run `sudo bin/tgen_test <BDF> "
                "--reset-only` to escalate through CXL Reset → PCIe Reset → "
                "sysfs remove+rescan.\n",
                elapsed_ms, (unsigned long long)val);
            tgen_dump_debug_regs(h, "check_ready timeout");
            tgen_dump_pf_pair_snapshot(h->bdf);
            return -1;
        }
    }
    DEBUG("[tgen_check_ready:dbg] DEVICE_READY = 0x%016llx — FSM idle\n",
          (unsigned long long)val);
    return 0;
}

/* Forensic dump of PCIe Status, AER, and every extended capability /
 * DVSEC on one PCI function. The caller is responsible for invoking us
 * once per function it wants snapshotted (see tgen_dump_pf_pair_snapshot
 * below, which calls us for both PF1 — the AVMM/CAFU path the test uses —
 * and PF0, where the Intel R-Tile AER + CXL DVSECs live). Fires when
 * tgen_run's step-4 poll times out, so an IP that stops responding leaves
 * diagnosable state in the log instead of a bare timeout. Best-effort:
 * every config-space read is silenced on failure because the device may
 * already be partially degraded. */
static void tgen_dump_dvsec_snapshot(const char *bdf)
{
    if (!bdf || !*bdf) {
        fprintf(stderr, "[tgen:dvsec] no BDF cached, skipping forensic dump\n");
        return;
    }

    struct avmm_cfg c;
    if (avmm_cfg_open(&c, bdf, /*writable=*/0) != 0) {
        fprintf(stderr, "[tgen:dvsec] open(%s) failed: %s\n",
                bdf, strerror(errno));
        return;
    }

    fprintf(stderr, "[tgen:dvsec] forensic snapshot for %s\n", bdf);

    /* Standard PCI Status @0x06 — MasterAbort / TargetAbort / DPE bits
     * surface bus errors that often accompany IP hangs. */
    uint32_t cmd_sta = 0;
    if (avmm_cfg_read32(&c, 0x04, &cmd_sta) == 0) {
        uint16_t status = (uint16_t)(cmd_sta >> 16);
        fprintf(stderr, "  PCI Cmd/Sta @0x04 = 0x%08x  "
                "(Status=0x%04x DPE=%u SigTA=%u RecTA=%u RecMA=%u SigSE=%u DPED=%u)\n",
                cmd_sta, status,
                (status >> 15) & 1, (status >> 14) & 1, (status >> 13) & 1,
                (status >> 12) & 1, (status >> 14) & 1, (status >> 8)  & 1);
    }

    /* Walk PCIe extended capabilities (start at 0x100). */
    uint32_t off = 0x100;
    uint32_t guard = 0;
    while (off >= 0x100 && off + 4 <= 0x1000 && guard++ < 64) {
        uint32_t hdr = 0;
        if (avmm_cfg_read32(&c, off, &hdr) != 0) break;
        uint16_t cap_id = (uint16_t)(hdr & 0xFFFF);
        uint8_t  ver    = (uint8_t)((hdr >> 16) & 0xF);
        uint16_t next   = (uint16_t)((hdr >> 20) & 0xFFF);
        if (cap_id == 0xFFFF || (cap_id == 0 && ver == 0 && next == 0)) break;

        if (cap_id == 0x0001 /* AER */) {
            uint32_t ue_sta = 0, ue_msk = 0, ue_sev = 0;
            uint32_t ce_sta = 0, ce_msk = 0;
            uint32_t hdr_log0 = 0, hdr_log1 = 0, hdr_log2 = 0, hdr_log3 = 0;
            avmm_cfg_read32(&c, off + 0x04, &ue_sta);
            avmm_cfg_read32(&c, off + 0x08, &ue_msk);
            avmm_cfg_read32(&c, off + 0x0C, &ue_sev);
            avmm_cfg_read32(&c, off + 0x10, &ce_sta);
            avmm_cfg_read32(&c, off + 0x14, &ce_msk);
            avmm_cfg_read32(&c, off + 0x1C, &hdr_log0);
            avmm_cfg_read32(&c, off + 0x20, &hdr_log1);
            avmm_cfg_read32(&c, off + 0x24, &hdr_log2);
            avmm_cfg_read32(&c, off + 0x28, &hdr_log3);
            fprintf(stderr, "  [AER @0x%03x] ver=%u next=0x%03x\n",
                    off, ver, next);
            fprintf(stderr, "    UE Sta =0x%08x  Mask=0x%08x  Sev =0x%08x\n",
                    ue_sta, ue_msk, ue_sev);
            fprintf(stderr, "    CE Sta =0x%08x  Mask=0x%08x\n",
                    ce_sta, ce_msk);
            if (ue_sta) {
                fprintf(stderr, "    *** UE bits set:");
                if (ue_sta & (1u<<4))  fprintf(stderr, " DataLinkProtocol");
                if (ue_sta & (1u<<5))  fprintf(stderr, " SurpriseDown");
                if (ue_sta & (1u<<12)) fprintf(stderr, " PoisonedTLP");
                if (ue_sta & (1u<<13)) fprintf(stderr, " FlowControl");
                if (ue_sta & (1u<<14)) fprintf(stderr, " CompletionTimeout");
                if (ue_sta & (1u<<15)) fprintf(stderr, " CompleterAbort");
                if (ue_sta & (1u<<16)) fprintf(stderr, " UnexpectedCompletion");
                if (ue_sta & (1u<<17)) fprintf(stderr, " ReceiverOverflow");
                if (ue_sta & (1u<<18)) fprintf(stderr, " MalformedTLP");
                if (ue_sta & (1u<<19)) fprintf(stderr, " ECRC");
                if (ue_sta & (1u<<20)) fprintf(stderr, " UnsupportedRequest");
                fprintf(stderr, "\n");
                fprintf(stderr, "    Header Log: %08x %08x %08x %08x\n",
                        hdr_log0, hdr_log1, hdr_log2, hdr_log3);
            }
        } else if (cap_id == 0x0023 /* DVSEC */) {
            uint32_t hdr1 = 0, hdr2 = 0;
            avmm_cfg_read32(&c, off + 0x04, &hdr1);
            avmm_cfg_read32(&c, off + 0x08, &hdr2);
            uint16_t vid = hdr1 & 0xFFFF;
            uint8_t  drv = (hdr1 >> 16) & 0xF;
            uint16_t dln = (hdr1 >> 20) & 0xFFF;
            uint16_t did = hdr2 & 0xFFFF;
            fprintf(stderr, "  [DVSEC @0x%03x] vid=0x%04x did=0x%04x rev=%u len=0x%x next=0x%03x\n",
                    off, vid, did, drv, dln, next);
            /* Dump up to 64 bytes of DVSEC payload so any vendor status
             * / counters that live in the first cacheline are visible. */
            uint32_t end = off + (dln ? (dln < 64 ? dln : 64) : 0x10);
            for (uint32_t p = off + 0x0C; p + 4 <= end; p += 4) {
                uint32_t v = 0;
                if (avmm_cfg_read32(&c, p, &v) != 0) break;
                fprintf(stderr, "    @+0x%02x = 0x%08x\n", p - off, v);
            }
        } else {
            fprintf(stderr, "  [ExtCap @0x%03x] ID=0x%04x ver=%u next=0x%03x\n",
                    off, cap_id, ver, next);
        }

        if (next == 0 || next == off) break;
        off = next;
    }

    avmm_cfg_close(&c);
}

/* Dump a region of MMIO from a BDF's BAR. Used to dump the CXL
 * component-registers and CXL device-registers blocks at PF0 BAR0 +
 * offset, where the IP exposes RAS / link-status / cache-state info that
 * isn't reachable through config space. Best-effort: if the BAR is
 * disabled (Mem bit off in PCI Command, e.g. /sys enable=0 on PF0), the
 * mmap will likely succeed but reads return all-FF; we still log the
 * region so the user can spot that pattern. */
static void tgen_dump_bar_region(const char *bdf, int bar_idx,
                                 size_t off, size_t len, const char *tag)
{
    struct avmm_mem m;
    if (avmm_mem_open(&m, bdf, bar_idx, /*writable=*/0) != 0) {
        fprintf(stderr, "  [bar%d] open(%s) failed: %s — "
                "BAR may be disabled (Mem bit off / sysfs enable=0)\n",
                bar_idx, bdf, strerror(errno));
        return;
    }

    fprintf(stderr, "  [bar%d @+0x%05lx] %s, %zu bytes\n",
            bar_idx, (unsigned long)off, tag, len);

    /* Sample a few words first; if all FF, the BAR is disabled and there's
     * no point dumping the rest — just say so. */
    uint32_t probe = 0;
    if (avmm_mem_read32(&m, off, &probe) == 0 && probe == 0xFFFFFFFFu) {
        fprintf(stderr, "    @+0x%05lx: ffffffff (... reads all FF; BAR "
                "disabled?  skipping rest of region)\n",
                (unsigned long)off);
        avmm_mem_close(&m);
        return;
    }

    for (size_t i = 0; i < len; i += 16) {
        uint32_t a = 0, b = 0, c = 0, d = 0;
        avmm_mem_read32(&m, off + i + 0,  &a);
        avmm_mem_read32(&m, off + i + 4,  &b);
        avmm_mem_read32(&m, off + i + 8,  &c);
        avmm_mem_read32(&m, off + i + 12, &d);
        fprintf(stderr, "    @+0x%05lx: %08x %08x %08x %08x\n",
                (unsigned long)(off + i), a, b, c, d);
    }
    avmm_mem_close(&m);
}

/* Dump forensic snapshots for both the BDF the test is driving (typically
 * PF1, the CAFU/AVMM endpoint) AND the matching PF0 of the same device.
 * Rationale from observed lspci output: on this Intel R-Tile CXL IP, PF1
 * exposes essentially no extended caps (only Device Serial Number), while
 * PF0 carries the AER capability (with the all-important CompletionTimeout
 * status bit) and every CXL DVSEC (CXLCap/Ctl/Sta/Sta2, HDM range, RAS,
 * etc.). Dumping only the driven BDF misses the registers that matter.
 *
 * PF0 is derived by replacing the function digit of the BDF (last char
 * after the trailing '.') with '0'. If we're already on PF0, nothing
 * extra is dumped. */
static void tgen_dump_pf_pair_snapshot(const char *bdf)
{
    if (!bdf || !*bdf) {
        fprintf(stderr, "[tgen:dvsec] no BDF cached, skipping forensic dump\n");
        return;
    }

    tgen_dump_dvsec_snapshot(bdf);

    char sibling[64];
    size_t n = strnlen(bdf, sizeof(sibling) - 1);
    memcpy(sibling, bdf, n);
    sibling[n] = '\0';

    if (n >= 2 && sibling[n - 2] == '.' && sibling[n - 1] != '0') {
        sibling[n - 1] = '0';
        fprintf(stderr,
                "\n[tgen:dvsec] also dumping sibling PF0 "
                "(CXL DVSECs + AER live here): %s\n", sibling);
        tgen_dump_dvsec_snapshot(sibling);

        /* CXL component-registers / device-registers MMIO blocks live in
         * PF0 BAR0 at fixed offsets advertised by the Register Locator
         * DVSEC (1e98:0008). On this device per lspci:
         *   Block1 (component registers): bar0 + 0x150000
         *   Block2 (CXL device registers): bar0 + 0x180000
         * These regs carry RAS/CESta/UESta/cache-state info the DVSECs
         * don't expose. Dump 256 bytes of each. */
        fprintf(stderr, "\n[tgen:bar0] PF0 CXL MMIO regs (256 B each):\n");
        tgen_dump_bar_region(sibling, 0, 0x150000, 0x100,
                             "CXL component registers");
        tgen_dump_bar_region(sibling, 0, 0x180000, 0x100,
                             "CXL device registers");
    }
}

/* Snapshot the four debug registers and print with a tag. Used by tgen_run's
 * poll loop when a task takes longer than expected, so a hang produces
 * actionable state instead of a silent loop. */
static void tgen_dump_debug_regs(tgen_handle_t *h, const char *tag)
{
    uint64_t st = 0, cnt = 0, axi = 0, addr = 0, done = 0, ready = 0;
    (void)reg_rd64(h, TGEN_DEVICE_READY,   &ready);
    (void)reg_rd64(h, TGEN_LAST_TASK_DONE, &done);
    (void)reg_rd64(h, TGEN_DBG_STATE,      &st);
    (void)reg_rd64(h, TGEN_DBG_COUNTERS,   &cnt);
    (void)reg_rd64(h, TGEN_DBG_CURR_ADDR,  &addr);
    (void)reg_rd64(h, TGEN_DBG_AXI_CHAN,   &axi);

    fprintf(stderr,
        "[tgen:%s]\n"
        "  DEVICE_READY   = 0x%016llx\n"
        "  LAST_TASK_DONE = 0x%016llx (status=0x%x)\n"
        "  DBG_STATE      = 0x%016llx (state=%u write=%u err=%u id=%u)\n"
        "  DBG_COUNTERS   = 0x%016llx (req=%u resp=%u)\n"
        "  DBG_CURR_ADDR  = 0x%016llx\n"
        "  DBG_AXI_CHAN   = 0x%016llx "
        "(AW v/r=%u/%u  W v/r=%u/%u  B v/r=%u/%u  AR v/r=%u/%u  R v/r=%u/%u)\n",
        tag,
        (unsigned long long)ready,
        (unsigned long long)done, (unsigned)(done & 0x7u),
        (unsigned long long)st,
        (unsigned)(st & 0x7u), (unsigned)((st >> 3) & 1),
        (unsigned)((st >> 4) & 0x3), (unsigned)(st >> 32),
        (unsigned long long)cnt,
        (unsigned)(cnt & 0xFFFFFFFFu), (unsigned)(cnt >> 32),
        (unsigned long long)addr,
        (unsigned long long)axi,
        (unsigned)((axi >>  1) & 1), (unsigned)((axi >>  0) & 1),
        (unsigned)((axi >>  3) & 1), (unsigned)((axi >>  2) & 1),
        (unsigned)((axi >>  5) & 1), (unsigned)((axi >>  4) & 1),
        (unsigned)((axi >> 33) & 1), (unsigned)((axi >> 32) & 1),
        (unsigned)((axi >> 35) & 1), (unsigned)((axi >> 34) & 1));
}

/* ---- config packing ----------------------------------------------------- */

/* The ONE place a tgen_config_t becomes a TGEN_CACHE_HINT register value.
 *
 * Both launch paths — tgen_run_timed() (single port) and tgen_write_cfg_regs()
 * (each leg of a two-port batch) — call this. They used to carry a copy each,
 * a mirror pair with nothing to catch divergence at compile time, and that is
 * how bit 7 was lost: when the RTL grew d2h_bypass, both copies went on
 * masking the caller's hint with 0xF and neither had a term for the new bit.
 *
 * Pure by design (no handle, no MMIO) so tests/unit can pin the packing with
 * no hardware on the machine.
 */
uint64_t tgen_pack_hint_reg(const tgen_config_t *cfg)
{
    /* Field layout lives once, next to the TGEN_HINT_* defines in
     * traffic_generator.h; the RTL decodes 12 bits (traffic_generator_pkg.sv,
     * TGEN_CACHE_HINT_REG).
     *
     * cache_hint is masked to 4 bits deliberately: every bit above [3:0] is
     * owned by a NAMED struct member, never by the hint value, so the hint
     * tables (TGEN_HINT_RD_* / _WR_* / _EXT_*) stay 4-bit and no caller can
     * smuggle a mode bit through them.
     *
     * The FPGA gates do_followup_rd on (direction==write && cfg_times==1), so
     * passing that bit through with times>1 is harmless — it becomes a plain
     * write task. */
    return (uint64_t)(cfg->cache_hint & 0xFu)
         | (uint64_t)(cfg->is_write       ? TGEN_HINT_WRITE_BIT       : 0u)
         | (uint64_t)(cfg->do_followup_rd ? TGEN_HINT_FOLLOWUP_RD_BIT : 0u)
         | (uint64_t)(cfg->target_hdm     ? TGEN_HINT_TARGET_HDM_BIT  : 0u)
         | (uint64_t)(cfg->d2h_bypass     ? TGEN_HINT_D2H_BYPASS_BIT  : 0u)
         | ((uint64_t)(cfg->read_hint & TGEN_HINT_RD_HINT_MASK)
            << TGEN_HINT_RD_HINT_SHIFT);
}

/* ---- walker (fpga_spec §4.13, doc/tgen_walker_host_guide.md) -------------
 *
 * Hand-synced with traffic_generator_pkg.sv TGEN_WALK_*. The pure functions
 * here are mirrors of RTL decisions; tests/unit/tgen_abi_test.c pins them.
 */

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

uint64_t tgen_walk_pack_ctrl(const tgen_walk_cfg_t *w)
{
    if (!w || !w->en) return 0;
    return TGEN_WALK_CTRL_EN_BIT
         | (w->gray ? TGEN_WALK_CTRL_GRAY_BIT : 0u)
         | ((uint64_t)((unsigned)w->mode & 3u) << TGEN_WALK_CTRL_MODE_SHIFT)
         | ((uint64_t)((unsigned)w->m & TGEN_WALK_CTRL_M_MASK)
            << TGEN_WALK_CTRL_M_SHIFT);
}

int tgen_walk_unpack_id(uint64_t id, int *version, int *nbasis,
                        int *klo, int *khi)
{
    if ((id & 0xFFFFu) != TGEN_WALK_ID_MAGIC) return -1;
    if (version) *version = (int)((id >> 16) & 0xFFu);
    if (nbasis)  *nbasis  = (int)((id >> 24) & 0xFFu);
    if (klo)     *klo     = (int)((id >> 32) & 0xFFu);
    if (khi)     *khi     = (int)((id >> 40) & 0xFFu);
    return 0;
}

void tgen_walk_unpack_status(uint64_t st, tgen_walk_rb_t *rb)
{
    if (!rb) return;
    rb->cnt  = (uint32_t)(st & TGEN_WALK_STATUS_CNT_MASK);
    rb->en   = (int)((st >> 24) & 1u);
    rb->gray = (int)((st >> 25) & 1u);
    rb->mode = (int)((st >> 26) & 3u);
    rb->m    = (int)((st >> 28) & 0x1Fu);
}

int tgen_walk_validate(const tgen_config_t *cfg, uint32_t mode,
                       char *why, size_t why_len)
{
#define WALK_BAD(...)                                             \
    do {                                                          \
        if (why && why_len) snprintf(why, why_len, __VA_ARGS__);  \
        return -1;                                                \
    } while (0)

    if (!cfg) WALK_BAD("config must not be NULL");
    if (!cfg->walk.en) return 0;      /* the legacy ABI cannot see this guard */

    /* Rows 1-5 mirror tgen_walk_launch_bad_s() in traffic_generator_pkg.sv. */
    if (cfg->walk.m > TGEN_WALK_NBASIS)
        WALK_BAD("walk.m = %d, but only %d basis registers exist",
                 cfg->walk.m, TGEN_WALK_NBASIS);
    if (cfg->walk.m < 0)
        WALK_BAD("walk.m = %d is negative", cfg->walk.m);
    if (cfg->walk.mode == TGEN_WALK_MODE_RSVD)
        WALK_BAD("walk.mode = 3 is a reserved encoding");
    if (cfg->do_followup_rd)
        WALK_BAD("do_followup_rd re-reads cfg_address, which is not a member "
                 "of the walked family");
    if (cfg->walk.mode != TGEN_WALK_ISSUE &&
        (mode & TGEN_MODE_PRESSURE) && cfg->pressure_ops == 0u)
        WALK_BAD("a shadow run under manual pressure (PRESSURE_OPS = 0) can "
                 "never terminate: it issues nothing, so nothing counts");
    if (cfg->walk.mode != TGEN_WALK_ISSUE && (mode & TGEN_MODE_FENCE_WRITES))
        WALK_BAD("a fenced shadow run waits for a B response that a shadow "
                 "run never gets");

    /* Rows 6-7 are bank-shape rules the RTL cannot refuse, because the
     * registers silently drop the offending bits instead. They are here so
     * the caller learns before the readback compare turns them into an EIO. */
    if (cfg->walk.base & 0x3Full)
        WALK_BAD("walk.base = 0x%llx is not 64 B aligned; the tree rewrites "
                 "only PA[51:6] and passes [5:0] through",
                 (unsigned long long)cfg->walk.base);
    for (int j = 0; j < cfg->walk.m; j++)
        if (cfg->walk.basis[j] & ~TGEN_WALK_BASIS_MASK)
            WALK_BAD("walk.basis[%d] = 0x%llx has bits outside PA[51:6]; "
                     "TGEN_WALK_BASIS drops them (RAZ/WI)",
                     j, (unsigned long long)cfg->walk.basis[j]);

    return 0;
#undef WALK_BAD
}

int tgen_walk_probe(tgen_handle_t *h, uint64_t *id)
{
    uint64_t v = 0;

    if (!h) { errno = EINVAL; return -1; }
    if (reg_rd64(h, TGEN_WALK_ID_REG(1), &v)) return -1;
    if (id) *id = v;
    if (tgen_walk_unpack_id(v, NULL, NULL, NULL, NULL)) {
        fprintf(stderr, "tgen_walk: TGEN_WALK_ID = 0x%016llx, expected magic "
                "0x%04x. This bitstream has no walker: BAR offset 0x%04x "
                "decodes to SLAVE_NONE, so bank writes vanish and reads "
                "return 0. Check avmm_check_version()'s TIMESTAMP and "
                "reflash.\n",
                (unsigned long long)v, (unsigned)TGEN_WALK_ID_MAGIC,
                (unsigned)TGEN_WALK_BANK(1));
        errno = ENODEV;
        return -1;
    }
    return 0;
}

/* Write BASE, the 16 BASIS and CTRL for @port, then read all 18 back and
 * compare. The readback is the second line of defence behind tgen_walk_probe():
 * on a bitstream without the walker every write vanishes, and without this the
 * task would degrade into a plain stride run that completes successfully and
 * answers a different question.
 *
 * With walk.en == 0 only CTRL := 0 is written. That is the sticky rule (see
 * traffic_generator.h): a zero-initialised tgen_config_t disarms the walker,
 * so every caller written before the walker existed keeps working unchanged
 * AND cannot inherit someone else's address family. */
static int tgen_walk_write_bank(tgen_handle_t *h, int port,
                                const tgen_walk_cfg_t *w)
{
    uint64_t ctrl, v;
    int j;

    if (port < 0 || port >= TGEN_WALK_NPORT) { errno = EINVAL; return -1; }
    if (!w || !w->en)
        return reg_wr64(h, TGEN_WALK_CTRL_REG(port), 0ull);

    if (reg_wr64(h, TGEN_WALK_BASE_REG(port), w->base)) return -1;
    for (j = 0; j < TGEN_WALK_NBASIS; j++)
        if (reg_wr64(h, TGEN_WALK_BASIS_REG(port, j),
                     j < w->m ? w->basis[j] : 0ull)) return -1;

    ctrl = tgen_walk_pack_ctrl(w);
    if (reg_wr64(h, TGEN_WALK_CTRL_REG(port), ctrl)) return -1;

    if (reg_rd64(h, TGEN_WALK_BASE_REG(port), &v) || v != w->base) goto bad;
    for (j = 0; j < TGEN_WALK_NBASIS; j++) {
        /* The register keeps PA[51:6] only, so compare against what it CAN
         * hold — a mask with junk in [5:0] must fail here, not silently run. */
        uint64_t want = (j < w->m ? w->basis[j] : 0ull) & TGEN_WALK_BASIS_MASK;
        if (reg_rd64(h, TGEN_WALK_BASIS_REG(port, j), &v) || v != want)
            goto bad;
    }
    if (reg_rd64(h, TGEN_WALK_CTRL_REG(port), &v) || v != ctrl) goto bad;
    return 0;

bad:
    fprintf(stderr, "tgen_walk: bank %d readback mismatch. Either this "
            "bitstream has no walker (0x%04x is SLAVE_NONE — writes are "
            "dropped, reads return 0; run tgen_walk_probe() first), or a mask "
            "carried bits outside PA[51:6] (RAZ/WI mask 0x%016llx).\n",
            port, (unsigned)TGEN_WALK_BANK(port),
            (unsigned long long)TGEN_WALK_BASIS_MASK);
    errno = EIO;
    return -1;
}

/* The launch-time gate every path shares: validate against the mode this task
 * will actually run under, then program the bank. TGEN_MODE is a separate
 * sticky register the driver does not own, so it is READ here rather than
 * assumed — and only when the task walks, so a legacy caller pays nothing. */
static int tgen_walk_arm(tgen_handle_t *h, int port, const tgen_config_t *cfg)
{
    char     why[224];
    uint64_t modev = 0;

    if (cfg->walk.en) {
        if (reg_rd64(h, TGEN_MODE_REG, &modev)) {
            fprintf(stderr, "tgen_walk: failed to read TGEN_MODE_REG: %s\n",
                    strerror(errno));
            return -1;
        }
        if (tgen_walk_validate(cfg, (uint32_t)modev, why, sizeof why)) {
            fprintf(stderr, "tgen_walk: refused host-side, nothing was "
                    "written: %s\n", why);
            errno = EINVAL;
            return -1;
        }
    }
    return tgen_walk_write_bank(h, port, &cfg->walk);
}

int tgen_walk_readback(tgen_handle_t *h, int port, tgen_walk_rb_t *rb)
{
    uint64_t st;

    if (!h || !rb || port < 0 || port >= TGEN_WALK_NPORT) {
        errno = EINVAL;
        return -1;
    }
    if (reg_rd64(h, TGEN_WALK_STATUS_REG(port), &st)) return -1;
    tgen_walk_unpack_status(st, rb);
    if (reg_rd64(h, TGEN_WALK_ADDR_RB_REG(port), &rb->addr_rb)) return -1;
    return reg_rd64(h, TGEN_WALK_ACC_REG(port), &rb->acc);
}

int tgen_walk_step(tgen_handle_t *h, int port, uint32_t expect_cnt,
                   uint64_t *addr, uint32_t timeout_us)
{
    uint64_t t0, st;

    if (!h || port < 0 || port >= TGEN_WALK_NPORT) { errno = EINVAL; return -1; }
    if (reg_wr64(h, TGEN_WALK_STEP_REG(port), 1ull)) return -1;

    /* POLL, do not count. The STEP write is a pulse: one that arrives while
     * the engine is not in EXEC_REQ is dropped with no error anywhere, so the
     * only proof a step landed is cnt moving. */
    t0 = mono_us();
    for (;;) {
        if (reg_rd64(h, TGEN_WALK_STATUS_REG(port), &st)) return -1;
        if ((uint32_t)(st & TGEN_WALK_STATUS_CNT_MASK) == expect_cnt) break;
        if (mono_us() - t0 > (uint64_t)timeout_us) {
            fprintf(stderr, "tgen_walk_step: port %d cnt stuck at %u waiting "
                    "for %u after %u us — the STEP pulse was dropped (engine "
                    "not in EXEC_REQ). Check TGEN_DBG_STATE, and confirm the "
                    "launch was NON-blocking.\n",
                    port, (unsigned)(st & TGEN_WALK_STATUS_CNT_MASK),
                    expect_cnt, timeout_us);
            errno = ETIMEDOUT;
            return -1;
        }
    }
    return addr ? reg_rd64(h, TGEN_WALK_ADDR_RB_REG(port), addr) : 0;
}

/* ========================================================================
 * Partial write — the AXI byte strobe (ds 2026-09-10 §3.1).
 *
 * Four functions, and the important one is tgen_pw_arm(): it is called from
 * BOTH launch paths, on EVERY task, exactly like tgen_walk_arm(). That is what
 * makes "the strobe this task runs with is the strobe this config asked for"
 * true by construction rather than by remembering — the register is sticky, and
 * a mask left behind by another process turns a full-line write into a partial
 * one with no error anywhere.
 * ======================================================================== */

static const struct { const char *name; uint64_t wstrb; } tgen_wstrb_tab[] = {
    { "full64",        TGEN_WSTRB_FULL  },
    { "lo8",           TGEN_WSTRB_LO8   },
    { "lo32",          TGEN_WSTRB_LO32  },
    { "lo63",          TGEN_WSTRB_LO63  },
    { "hi8",           TGEN_WSTRB_HI8   },
    { "alternating32", TGEN_WSTRB_ALT32 },
};

uint64_t tgen_wstrb_from_name(const char *name)
{
    size_t i;
    if (!name) return 0;
    for (i = 0; i < sizeof tgen_wstrb_tab / sizeof tgen_wstrb_tab[0]; i++)
        if (!strcmp(name, tgen_wstrb_tab[i].name))
            return tgen_wstrb_tab[i].wstrb;
    return 0;
}

const char *tgen_wstrb_name(uint64_t wstrb)
{
    size_t i;
    uint64_t w = tgen_wstrb_resolve(wstrb);
    for (i = 0; i < sizeof tgen_wstrb_tab / sizeof tgen_wstrb_tab[0]; i++)
        if (w == tgen_wstrb_tab[i].wstrb) return tgen_wstrb_tab[i].name;
    return NULL;
}

int tgen_pw_supported(tgen_handle_t *h)
{
    uint64_t v = 0;

    if (!h) return 0;
    if (reg_rd64(h, TGEN_PW_ID_REG(1), &v)) return 0;
    return v == TGEN_PW_ID_EXPECT;
}

int tgen_pw_probe(tgen_handle_t *h, uint64_t *id)
{
    uint64_t v = 0;

    if (!h) { errno = EINVAL; return -1; }
    if (reg_rd64(h, TGEN_PW_ID_REG(1), &v)) return -1;
    if (id) *id = v;
    if (v != TGEN_PW_ID_EXPECT) {
        fprintf(stderr,
                "tgen_pw: TGEN_PW_ID = 0x%016llx, expected 0x%016llx "
                "(magic 0x%04x \"PW\"). This bitstream has no partial-write "
                "support: 0x%04x is the walker bank's reserved tail, so the "
                "mask write is DROPPED and the engine drives all-ones. The "
                "task would still succeed and would still be a FULL-LINE "
                "WOWrInvF/ItoMWr — which is why this is refused instead of "
                "warned about. Load an image whose TIMESTAMP is 2026-09-10 or "
                "later.\n",
                (unsigned long long)v, (unsigned long long)TGEN_PW_ID_EXPECT,
                (unsigned)TGEN_PW_ID_MAGIC, (unsigned)TGEN_PW_ID_REG(1));
        errno = ENODEV;
        return -1;
    }
    return 0;
}

int tgen_pw_readback(tgen_handle_t *h, int port, uint64_t *witness,
                     uint64_t *pbeats)
{
    uint64_t v;

    if (!h || port < 0 || port >= TGEN_WALK_NPORT) { errno = EINVAL; return -1; }
    if (witness) {
        if (reg_rd64(h, TGEN_PW_WITNESS_REG(port), &v)) return -1;
        *witness = v;
    }
    if (pbeats) {
        if (reg_rd64(h, TGEN_PW_PBEATS_REG(port), &v)) return -1;
        *pbeats = v & TGEN_PW_PBEATS_MASK;
    }
    return 0;
}

int tgen_pw_disarm(tgen_handle_t *h)
{
    int rc = 0, p;

    if (!h) { errno = EINVAL; return -1; }
    for (p = 0; p < TGEN_WALK_NPORT; p++)
        if (reg_wr64(h, TGEN_PW_WSTRB_REG(p), TGEN_WSTRB_FULL)) rc = -1;
    if (rc)
        fprintf(stderr, "tgen_pw_disarm: FAILED — TGEN_PW_WSTRB may still hold "
                "a partial mask. It is sticky across soft reset and across "
                "process exit, so the next ordinary full-line write would "
                "silently become a partial one under the wrong opcode. Clear "
                "it by hand: 64-bit write of 0xFFFFFFFFFFFFFFFF to BAR2 "
                "offsets 0x%04x and 0x%04x.\n",
                (unsigned)TGEN_PW_WSTRB_REG(1),
                (unsigned)TGEN_PW_WSTRB_REG(0));
    return rc;
}

/* Program one port's strobe and read it back. Called on EVERY launch, partial
 * or not, for the sticky reason above.
 *
 * THE CAPABILITY PROBE IS ONLY PAID BY A PARTIAL TASK. A full-line task writes
 * all-ones, which is the reset value and the value an old bitstream behaves as
 * anyway, so a dropped write changes nothing and the readback compare is
 * skipped — otherwise every legacy caller would start failing on every image
 * built before today. A task that actually asks for a mask pays both. */
static int tgen_pw_arm(tgen_handle_t *h, int port, const tgen_config_t *cfg)
{
    uint64_t want = tgen_wstrb_resolve(cfg->wstrb);
    uint64_t v;

    if (port < 0 || port >= TGEN_WALK_NPORT) { errno = EINVAL; return -1; }

    if (want == TGEN_WSTRB_FULL)
        return reg_wr64(h, TGEN_PW_WSTRB_REG(port), TGEN_WSTRB_FULL);

    if (!cfg->is_write) {
        fprintf(stderr, "tgen_pw: a byte strobe was given for a READ task "
                "(wstrb 0x%016llx). Reads have no W beat; this config would "
                "measure a full read under a partial-write name.\n",
                (unsigned long long)want);
        errno = EINVAL;
        return -1;
    }
    if (tgen_pw_probe(h, NULL)) return -1;      /* prints the reason */
    if (reg_wr64(h, TGEN_PW_WSTRB_REG(port), want)) return -1;
    if (reg_rd64(h, TGEN_PW_WSTRB_REG(port), &v)) return -1;
    if (v != want) {
        fprintf(stderr, "tgen_pw: bank %d strobe readback 0x%016llx != "
                "0x%016llx written. Nothing was launched.\n",
                port, (unsigned long long)v, (unsigned long long)want);
        errno = EIO;
        return -1;
    }
    return 0;
}

int tgen_walk_disarm(tgen_handle_t *h)
{
    int rc = 0, p;

    if (!h) { errno = EINVAL; return -1; }
    for (p = 0; p < TGEN_WALK_NPORT; p++)
        if (reg_wr64(h, TGEN_WALK_CTRL_REG(p), 0ull)) rc = -1;
    if (rc)
        fprintf(stderr, "tgen_walk_disarm: FAILED — TGEN_WALK_CTRL may still "
                "be armed on this device. It is sticky across soft reset and "
                "across process exit, so the next ordinary stride task would "
                "silently walk a stale address family. Clear it by hand: "
                "64-bit write of 0 to BAR2 offsets 0x%04x and 0x%04x.\n",
                (unsigned)TGEN_WALK_CTRL_REG(1),
                (unsigned)TGEN_WALK_CTRL_REG(0));
    return rc;
}

/* ---- global outstanding window ------------------------------------------ */
/*
 * See include/device/traffic_generator.h for the register layout and why every
 * non-zero N is capability-gated. The one rule that is easy to get wrong: a
 * bitstream WITHOUT the limiter answers every read here with 0 and drops every
 * write, so "I programmed N = 4 and the status says O = 0" is exactly what an
 * absent limiter looks like. Only the CAP magic separates the two.
 */

int tgen_window_probe(tgen_handle_t *h, uint64_t *cap, int *version,
                      int *nwidth)
{
    uint64_t v = 0;

    if (!h) { errno = EINVAL; return -1; }
    if (reg_rd64(h, TGEN_WINDOW_CAP_REG, &v)) return -1;
    if (cap) *cap = v;
    if ((unsigned)(v & 0xFFFFu) != TGEN_WINDOW_CAP_MAGIC) {
        errno = ENODEV;
        return -1;
    }
    if (version) *version = (int)((v >> 16) & 0xFFu);
    if (nwidth)  *nwidth  = (int)((v >> 24) & 0xFFu);
    return 0;
}

int tgen_window_status(tgen_handle_t *h, uint32_t *outstanding,
                       uint32_t *reserved, uint32_t *interval_max,
                       int *underflow)
{
    uint64_t v = 0;

    if (!h) { errno = EINVAL; return -1; }
    if (reg_rd64(h, TGEN_WINDOW_STATUS_REG, &v)) return -1;
    if (outstanding)  *outstanding  = (uint32_t)( v        & 0xFFFFu);
    if (reserved)     *reserved     = (uint32_t)((v >> 16) & 0xFFFFu);
    if (interval_max) *interval_max = (uint32_t)((v >> 32) & 0xFFFFu);
    if (underflow)    *underflow    = (int)((v >> 48) & 1u);
    return 0;
}

int tgen_window_set(tgen_handle_t *h, uint32_t n)
{
    uint32_t o = 0, r = 0;

    if (!h) { errno = EINVAL; return -1; }

    /* N = 0 is the legacy path and must stay writable on every image: the
     * write is a no-op on a bitstream with no limiter, and the caller has
     * asked for exactly the behaviour that image already has. */
    if (n == 0)
        return reg_wr64(h, TGEN_WINDOW_CTRL_REG, 0ull);

    if (n > TGEN_WINDOW_N_MAX) { errno = ERANGE; return -1; }

    if (tgen_window_probe(h, NULL, NULL, NULL)) {
        fprintf(stderr, "tgen_window: --max-outstanding %u needs a bitstream "
                "with the AXI window limiter; TGEN_WINDOW_CAP (BAR2 0x%04x) "
                "reads 0, so this image has none and the cap would be "
                "silently dropped. Run with 0 (unbounded) or load a limiter "
                "bitstream.\n", (unsigned)n, (unsigned)TGEN_WINDOW_CAP_REG);
        errno = ENODEV;
        return -1;
    }
    if (tgen_window_status(h, &o, &r, NULL, NULL)) return -1;
    if (o || r) {
        fprintf(stderr, "tgen_window: refusing to change N with the generator "
                "not drained (O = %u, R = %u). Stop and drain first.\n",
                (unsigned)o, (unsigned)r);
        errno = EBUSY;
        return -1;
    }
    return reg_wr64(h, TGEN_WINDOW_CTRL_REG, (uint64_t)n);
}

/* ---- core task runner --------------------------------------------------- */

int tgen_run(tgen_handle_t *h, const tgen_config_t *cfg, tgen_status_t *out)
{
    return tgen_run_timed(h, cfg, out, /*out_cycles=*/NULL);
}

int tgen_run_timed(tgen_handle_t *h, const tgen_config_t *cfg,
                   tgen_status_t *out, uint32_t *out_cycles)
{
    if (tgen_prepare(h, cfg)) return -1;
    return tgen_run_prepared_timed(h, out, out_cycles);
}

int tgen_prepare(tgen_handle_t *h, const tgen_config_t *cfg)
{
    if (!h || !cfg) { errno = EINVAL; return -1; }
    int rc;

    /* 0. Reset FSM and drain any in-flight AXI responses. No settle delay is
     * needed after the drain: SOFT_RESET is an in-order command through the
     * same FIFO as tasks, and the RTL contract is "write SOFT_RESET=1, then
     * wait until DEVICE_READY returns to 1" — which step 1 polls. Skipped
     * when cfg->skip_reset is set, so current_id (= awid) carries over from
     * the previous task. */
    if (!cfg->skip_reset) {
        DEBUG("[tgen_run:dbg] step 0: soft reset ...\n");
        if ((rc = tgen_reset(h))) return -1;
    } else {
        DEBUG("[tgen_run:dbg] step 0: SKIPPED (skip_reset=1)\n");
    }

    /* 1. Wait until the FSM is idle.
     *
     * Note: this function does not flush the DCOH cache. FLUSH_HOST is the
     * heaviest extended op (PDF §2.2.2.2: it waits for all outstanding
     * requests across all AXI ports to drain before it accepts the AW
     * handshake) and will hang indefinitely if the IP is wedged. Tests that
     * need a known DCOH starting state should call tgen_ext_flush_line(addr)
     * for the specific addresses they care about, or tgen_ext_flush_host()
     * once at program startup when the IP is known healthy. */
    DEBUG("[tgen_run:dbg] step 1: polling DEVICE_READY ...\n");
    if ((rc = tgen_check_ready(h))) return -1;

    /* 2. Program configuration registers. The 12-bit hint word is packed by
     * tgen_pack_hint_reg(), which is shared with the two-port path so the two
     * cannot drift.
     *
     * TGEN_RATE and TGEN_PRESSURE_OPS are written on every task, not only in
     * pressure mode, and not only when the caller wants a nonzero value. Both
     * are sticky config registers that no reset clears, and both ride the
     * command payload, so writing them here is what stops a cap or a limit left
     * behind by someone else's pressure run from leaking into an ordinary task.
     * TGEN_RATE is the dangerous one of the pair: the engine's
     * `pace_off = (cfg_rate_inc == '0)` has no mode qualifier, so a leftover
     * cap throttles a plain batch with no error and no other symptom. They must
     * land BEFORE DATA_FRAME_VALID in step 3: the CSR snapshots the live config
     * registers into the command payload when the command is pushed, not when
     * the register is written. */
    uint64_t hint_reg = tgen_pack_hint_reg(cfg);
    uint64_t rate_inc = tgen_rate_inc_from_mops(cfg->mops);

    DEBUG("[tgen_run:dbg] step 2: writing config registers ...\n");
    if ((rc = reg_wr64(h, TGEN_ADDRESS_REG,       cfg->address))              ||
        (rc = reg_wr64(h, TGEN_PATTERN_REG,        cfg->pattern))              ||
        (rc = reg_wr64(h, TGEN_PATTERN_DELTA_REG,  cfg->pattern_delta))        ||
        (rc = reg_wr64(h, TGEN_TIMES_REG,          (uint64_t)cfg->times))      ||
        (rc = reg_wr64(h, TGEN_STRIDE_REG,         (uint64_t)cfg->stride))     ||
        (rc = reg_wr64(h, TGEN_CACHE_HINT_REG,     hint_reg))                  ||
        (rc = reg_wr64(h, TGEN_RATE_REG,           rate_inc))                  ||
        (rc = reg_wr64(h, TGEN_PRESSURE_OPS_REG,
                       (uint64_t)cfg->pressure_ops))) {
        fprintf(stderr, "tgen: failed to write config registers: %s\n",
                strerror(errno));
        return -1;
    }
    DEBUG("[tgen_run:dbg] step 2: config registers written"
          " (addr=0x%016lx times=%u stride=%u hint=0x%llx is_write=%d "
          "followup_rd=%d rd_hint=0x%x d2h_bypass=%d pressure_ops=%u "
          "rate_inc=%llu)\n",
          (unsigned long)cfg->address, cfg->times, cfg->stride,
          (unsigned long long)hint_reg, cfg->is_write,
          cfg->do_followup_rd, cfg->read_hint & 0xFu,
          cfg->d2h_bypass, cfg->pressure_ops,
          (unsigned long long)rate_inc);

    /* 2b. The walker bank for port 1 — LAUNCH_LEGACY always uses bank 1.
     * Written on EVERY task, walking or not: with walk.en == 0 this is a
     * single CTRL := 0, which is what stops a walk_en left behind by another
     * process from turning this stride task into a walk of a stale address
     * family. Fourth entry of the sticky-config rule.
     *
     * It lands here, AFTER the config registers and BEFORE the launch,
     * because BASE/BASIS cross into the AXI domain as a quasi-static bus and
     * are latched on cfg_load — the cycle the command packet pops out of the
     * FIFO. CTRL rides that same packet. Writing the bank after the launch
     * would arm the NEXT task, not this one. */
    if (tgen_walk_arm(h, 1, cfg)) return -1;

    /* 2c. The byte strobe, same port, same reason, same ordering constraint:
     * it is a quasi-static bus latched on cfg_load, so it has to be in place
     * before the launch. Written unconditionally — full line for every caller
     * that never heard of it. */
    if (tgen_pw_arm(h, 1, cfg)) return -1;

    return 0;
}

int tgen_run_prepared_timed(tgen_handle_t *h, tgen_status_t *out,
                            uint32_t *out_cycles)
{
    if (!h) { errno = EINVAL; return -1; }
    uint64_t val;
    int rc;

    /* 3. Launch the task. */
    DEBUG("[tgen_run:dbg] step 3: writing DATA_FRAME_VALID ...\n");
    if ((rc = reg_wr64(h, TGEN_DATA_FRAME_VALID, 1ull))) {
        fprintf(stderr, "tgen: failed to write DATA_FRAME_VALID: %s\n",
                strerror(errno));
        return -1;
    }
    DEBUG("[tgen_run:dbg] step 3: task launched\n");

    /* 4. Poll until the task completes (status non-zero).
     *
     * Dump debug regs every ~1 s of wall time and hard-abort after 5 s so a
     * stuck CXL IP surfaces as a diagnosable error instead of an infinite
     * loop. A single-beat task should complete in microseconds. */
    DEBUG("[tgen:dbg] step 4: polling LAST_TASK_DONE ...\n");
    struct timespec t_start, t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    time_t last_dump = 0;
    do {
        rc = reg_rd64(h, TGEN_LAST_TASK_DONE, &val);
        if (rc) {
            fprintf(stderr, "tgen: failed to read LAST_TASK_DONE: %s\n",
                    strerror(errno));
            return -1;
        }
        if ((val & 0x7u) != 0) break;

        clock_gettime(CLOCK_MONOTONIC, &t_now);
        long elapsed = t_now.tv_sec - t_start.tv_sec;
        if (elapsed >= 5) {
            tgen_dump_debug_regs(h, "step 4: timeout");
            tgen_dump_pf_pair_snapshot(h->bdf);
            fprintf(stderr, "tgen: step 4 timed out after %lds — "
                    "LAST_TASK_DONE never went non-zero\n", elapsed);
            return -1;
        }
        if (elapsed != last_dump && elapsed >= 1) {
            char tag[32];
            snprintf(tag, sizeof(tag), "step 4: t+%lds", elapsed);
            tgen_dump_debug_regs(h, tag);
            last_dump = elapsed;
        }
    } while (1);

    /* Extract status, overflow flag, and cycle count from the same atomic
     * 64-bit read. Layout matches the SV TGEN_LAST_TASK_DONE readback. */
    tgen_status_t status = (tgen_status_t)(val & 0x7u);
    int           ovfl   = (int)((val >> 3) & 0x1u);
    uint32_t      cycles = (uint32_t)(val >> 32);

    DEBUG("[tgen_run:dbg] step 4: LAST_TASK_DONE = 0x%016llx "
          "(status=0x%x ovfl=%d cycles=%u)\n",
          (unsigned long long)val, (unsigned)status, ovfl, cycles);

    if (ovfl) {
        fprintf(stderr, "tgen_run_timed: task latency overflowed the 32-bit "
                "counter (>%.1fs at %.1f MHz). cycles=0x%08x is saturated.\n",
                (double)0xFFFFFFFFu / (double)TGEN_TIMER_HZ,
                (double)TGEN_TIMER_HZ / 1e6, cycles);
    }

    if (out)        *out        = status;
    if (out_cycles) *out_cycles = cycles;

    /* 5. Acknowledge the completion so the FSM returns to S_IDLE. */
    DEBUG("[tgen_run:dbg] step 5: writing TASK_DONE_ACK ...\n");
    if ((rc = reg_wr64(h, TGEN_TASK_DONE_ACK, 1ull))) {
        fprintf(stderr, "tgen: failed to write TASK_DONE_ACK: %s\n",
                strerror(errno));
        return -1;
    }
    DEBUG("[tgen_run:dbg] step 5: ACK sent — status %s\n",
          tgen_status_str(status));

    return (status == TGEN_STATUS_SUCCESS) ? 0 : -1;
}

/* ---- two-port batches (fpga_spec §4.11) --------------------------------- */

int tgen_task_counts(tgen_handle_t *h, uint32_t *issued, uint32_t *responses)
{
    uint64_t v;
    if (!h || reg_rd64(h, TGEN_DBG_COUNTERS, &v)) return -1;
    if (issued) *issued = (uint32_t)v;
    if (responses) *responses = (uint32_t)(v >> 32);
    return 0;
}

/* Write the config registers for one port's leg of a batch. Same register set
 * and the same packer as tgen_run_timed step 2; kept as its own helper so the
 * two-port path cannot drift from the single-port one. TGEN_RATE and
 * TGEN_PRESSURE_OPS ride the CONFIG_Pn payload, so both must be written here,
 * before the CONFIG command is enqueued — and both are written on every leg,
 * paced or not, pressure or not, for the sticky-register reason spelled out in
 * step 2. That is also what lets the two ports carry different caps within one
 * batch: the cap is part of the leg's config, not a separate call the caller
 * has to remember to sequence correctly. */
static int tgen_write_cfg_regs(tgen_handle_t *h, int port,
                               const tgen_config_t *cfg)
{
    uint64_t hint_reg = tgen_pack_hint_reg(cfg);
    uint64_t rate_inc = tgen_rate_inc_from_mops(cfg->mops);

    if (reg_wr64(h, TGEN_ADDRESS_REG,       cfg->address)          ||
        reg_wr64(h, TGEN_PATTERN_REG,       cfg->pattern)          ||
        reg_wr64(h, TGEN_PATTERN_DELTA_REG, cfg->pattern_delta)    ||
        reg_wr64(h, TGEN_TIMES_REG,         (uint64_t)cfg->times)  ||
        reg_wr64(h, TGEN_STRIDE_REG,        (uint64_t)cfg->stride) ||
        reg_wr64(h, TGEN_CACHE_HINT_REG,    hint_reg)              ||
        reg_wr64(h, TGEN_RATE_REG,          rate_inc)              ||
        reg_wr64(h, TGEN_PRESSURE_OPS_REG,  (uint64_t)cfg->pressure_ops)) {
        fprintf(stderr, "tgen: failed to write config registers: %s\n",
                strerror(errno));
        return -1;
    }
    /* The walker bank belongs to the leg, not to the batch: CTRL rides each
     * port's CONFIG_Pp packet, so the two ports can carry different walk
     * configs out of one register bank. Arming it here rather than at the two
     * call sites is what makes "every launch path writes CTRL" true by
     * construction instead of by remembering. */
    if (tgen_walk_arm(h, port, cfg)) return -1;
    /* The strobe belongs to the leg for the same reason the walker bank does:
     * it is per port, so a batch can run a partial write on one port and a
     * full-line one on the other. */
    return tgen_pw_arm(h, port, cfg);
}

int tgen_wait_batch(tgen_handle_t *h, tgen_batch_result_t *out)
{
    return tgen_wait_batch_timeout(h, out, TGEN_BATCH_WAIT_MS);
}

int tgen_wait_batch_timeout(tgen_handle_t *h, tgen_batch_result_t *out,
                            uint32_t timeout_ms)
{
    uint64_t val, p0v, cnt, addr;
    struct timespec t_start, t_now;
    long last_dump = 0;
    int rc;

    clock_gettime(CLOCK_MONOTONIC, &t_start);
    for (;;) {
        if ((rc = reg_rd64(h, TGEN_LAST_TASK_DONE, &val))) {
            fprintf(stderr, "tgen_wait_batch: read LAST_TASK_DONE: %s\n",
                    strerror(errno));
            return -1;
        }
        if ((val & 0x7u) != 0) break;

        /* MILLISECONDS, not a difference of whole tv_sec. The old form fired
         * anywhere between 4.0 s and 5.0 s of true elapsed time depending on
         * where the first poll landed inside its second, so a caller could not
         * size an op budget against it — the nominal deadline was a whole
         * second longer than the guaranteed one. */
        clock_gettime(CLOCK_MONOTONIC, &t_now);
        long elapsed_ms = (t_now.tv_sec - t_start.tv_sec) * 1000L
                        + (t_now.tv_nsec - t_start.tv_nsec) / 1000000L;
        if (elapsed_ms >= (long)timeout_ms) {
            tgen_dump_debug_regs(h, "tgen_wait_batch: timeout");
            tgen_dump_pf_pair_snapshot(h->bdf);
            fprintf(stderr, "tgen_wait_batch: timed out after %ld ms (deadline "
                    "%u ms) — LAST_TASK_DONE never went non-zero\n",
                    elapsed_ms, timeout_ms);
            return -1;
        }
        if (elapsed_ms / 1000 != last_dump && elapsed_ms >= 1000) {
            char tag[40];
            last_dump = elapsed_ms / 1000;
            snprintf(tag, sizeof(tag), "tgen_wait_batch: t+%lds", last_dump);
            tgen_dump_debug_regs(h, tag);
        }
    }

    if (out) {
        memset(out, 0, sizeof(*out));
        out->agg            = (tgen_status_t)(val & 0x7u);
        /* Port 1 rides the historical registers. */
        out->p1.status      = out->agg;   /* refined below when p0 also ran */
        out->p1.cycles      = (uint32_t)(val >> 32);
        out->p1.cycles_ovfl = (int)((val >> 3) & 0x1u);
        if (!reg_rd64(h, TGEN_DBG_COUNTERS, &cnt)) {
            out->p1.req_counter  = (uint32_t)(cnt & 0xFFFFFFFFu);
            out->p1.resp_counter = (uint32_t)(cnt >> 32);
        }
        if (!reg_rd64(h, TGEN_DBG_CURR_ADDR, &addr))
            out->p1.curr_addr = addr;

        if (!reg_rd64(h, TGEN_P0_STATUS, &p0v)) {
            out->p0.status      = (tgen_status_t)(p0v & 0x7u);
            out->p0.cycles      = (uint32_t)(p0v >> 32);
            out->p0.cycles_ovfl = (int)((p0v >> 3) & 0x1u);
        }
        if (!reg_rd64(h, TGEN_P0_COUNTERS, &cnt)) {
            out->p0.req_counter  = (uint32_t)(cnt & 0xFFFFFFFFu);
            out->p0.resp_counter = (uint32_t)(cnt >> 32);
        }
        if (!reg_rd64(h, TGEN_P0_CURR_ADDR, &addr))
            out->p0.curr_addr = addr;
    }

    if ((rc = reg_wr64(h, TGEN_TASK_DONE_ACK, 1ull))) {
        fprintf(stderr, "tgen_wait_batch: write TASK_DONE_ACK: %s\n",
                strerror(errno));
        return -1;
    }

    return ((val & 0x7u) == TGEN_STATUS_SUCCESS) ? 0 : -1;
}

int tgen_cmd_settled(tgen_handle_t *h, uint32_t timeout_ms)
{
    struct timespec t0, now;
    uint64_t v = 0;
    long elapsed_ms;

    if (timeout_ms == 0) timeout_ms = TGEN_BATCH_WAIT_MS;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (reg_rd64(h, TGEN_CMD_REG, &v)) {
            fprintf(stderr, "tgen_cmd_settled: read TGEN_CMD_REG: %s\n",
                    strerror(errno));
            return -1;
        }
        if (!(v & TGEN_CMD_PENDING)) return 0;

        clock_gettime(CLOCK_MONOTONIC, &now);
        elapsed_ms = (now.tv_sec - t0.tv_sec) * 1000L
                   + (now.tv_nsec - t0.tv_nsec) / 1000000L;
        if (elapsed_ms >= (long)timeout_ms) {
            /* cmd_pending clears one CSR cycle (8 ns) after the push, so a
             * millisecond-scale wait means the CSR->AXI FIFO never drained:
             * the AXI clock domain is stopped, or the controller is wedged
             * holding four commands. Either way this is not a slow batch. */
            fprintf(stderr, "tgen_cmd_settled: cmd_pending stuck for %ld ms "
                    "(TGEN_CMD_REG=0x%016llx) — the CSR->AXI command FIFO is "
                    "not draining\n", elapsed_ms, (unsigned long long)v);
            tgen_dump_debug_regs(h, "tgen_cmd_settled: timeout");
            return -1;
        }
    }
}

void tgen_dual_split_cfg(const tgen_config_t *proto,
                         uint64_t addr, uint32_t times, uint32_t stride,
                         tgen_config_t *c1, tgen_config_t *c0)
{
    if (!proto || !c1 || !c0) return;

    *c1 = *proto;
    c1->address = addr;
    c1->times   = (times + 1u) / 2u;
    c1->stride  = stride * 2u;

    *c0 = *c1;
    c0->address = addr + stride;
    c0->times   = times / 2u;
}

void tgen_dual_halves_cfg(const tgen_config_t *proto1,
                          const tgen_config_t *proto0,
                          uint64_t addr, uint32_t times, uint32_t stride,
                          tgen_config_t *c1, tgen_config_t *c0)
{
    uint32_t n1;

    if (!proto1 || !proto0 || !c1 || !c0) return;

    /* The ceiling goes to port 1 for the same reason it does in the even/odd
     * split: times == 1 must degenerate to "port 1 only", never to two
     * engines armed with a zero-length task. */
    n1 = (times + 1u) / 2u;

    *c1 = *proto1;
    c1->address = addr;
    c1->times   = n1;
    c1->stride  = stride;

    /* The stride is NOT doubled here — the halves are contiguous, not
     * interleaved, so each port walks at the natural line stride. Doubling it
     * (the reflex carried over from tgen_dual_split_cfg) would make port 0
     * walk twice its half and run off the end of the task. */
    *c0 = *proto0;
    c0->address = addr + (uint64_t)n1 * (uint64_t)stride;
    c0->times   = times - n1;
    c0->stride  = stride;
}

int tgen_dual_launch(tgen_handle_t *h, const tgen_config_t *c1,
                     const tgen_config_t *c0, uint32_t timeout_ms)
{
    return tgen_dual_launch_modes(h, c1, TGEN_MODE_INHERIT,
                                  c0, TGEN_MODE_INHERIT, timeout_ms);
}

int tgen_dual_launch_modes(tgen_handle_t *h,
                           const tgen_config_t *c1, int mode1,
                           const tgen_config_t *c0, int mode0,
                           uint32_t timeout_ms)
{
    const int p1_on = c1 && c1->times > 0u;
    const int p0_on = c0 && c0->times > 0u;

    if (!h) return -1;
    /* SOME leg must be armed. Both NULL would START_BOTH two unconfigured
     * engines, which is a stale-bank launch wearing a legitimate call. */
    if (!p1_on && !p0_on) return -1;

    /* Port 1 leg. The whole config bank is written per leg, then CONFIG_P1
     * snapshots it into the command packet. TGEN_RATE rides along in the bank
     * for the reason in the header's sticky-config rule: it is the one field
     * the two legs are meant to differ on, and it must not be able to survive
     * from a previous leg or a previous process.
     *
     * TGEN_MODE rides along the same way — traffic_generator_csr.sv:322 does
     * `cmd_data.cfg.mode = cfg_mode`, so the CONFIG_Pn packet snapshots
     * whatever the register holds AT ENQUEUE TIME. It must therefore be written
     * BEFORE the command, exactly like the config bank. */
    if (p1_on) {
        if (mode1 != TGEN_MODE_INHERIT &&
            tgen_set_mode(h, (uint32_t)mode1))      return -1;
        if (tgen_write_cfg_regs(h, 1, c1))          return -1;
        if (tgen_cmd(h, TGEN_CMD_CONFIG_P1))        return -1;
    }

    /* The CSR is one command deep and builds the packet from the LIVE config
     * registers, so CONFIG_P1 must have been pushed before port 0's TIMES and
     * ADDRESS overwrite the bank. Skipping this wait does not fail loudly: the
     * packet still in the CSR picks up port 0's payload, both engines walk the
     * same half, and the batch completes SUCCESS with the expected op count.
     * The only tell would be that half the lines were never touched. */
    if (p0_on) {
        if (p1_on && tgen_cmd_settled(h, timeout_ms)) return -1;
        if (mode0 != TGEN_MODE_INHERIT &&
            tgen_set_mode(h, (uint32_t)mode0))      return -1;
        if (tgen_write_cfg_regs(h, 0, c0))          return -1;
        if (tgen_cmd(h, TGEN_CMD_CONFIG_P0))        return -1;
    }

    if (tgen_cmd_settled(h, timeout_ms))            return -1;
    if (tgen_cmd(h, TGEN_CMD_START_BOTH))           return -1;
    return 0;
}

int tgen_run_dual_split(tgen_handle_t *h,
                        uint64_t addr, uint32_t times, uint32_t stride,
                        uint8_t hint4, int is_write, int target_hdm,
                        double mops_p1, double mops_p0,
                        tgen_batch_result_t *out,
                        tgen_bstat_t *bstat, uint32_t timeout_ms)
{
    tgen_config_t proto, c1, c0;
    int rc;

    if (bstat) memset(bstat, 0, sizeof(*bstat));

    if (times == 0) {
        fprintf(stderr, "tgen_run_dual_split: times must be >= 1\n");
        return -1;
    }

    /* Even/odd split: the union of the two streams is exactly the contiguous
     * single-port walk of (addr, times, stride). Port 1 takes the ceiling so a
     * times==1 request degenerates to "port 1 only", with port 0 given no work
     * rather than a zero-length task. */
    memset(&proto, 0, sizeof(proto));
    proto.cache_hint = hint4;
    proto.is_write   = is_write;
    proto.target_hdm = target_hdm;
    /* The memset leaves d2h_bypass=0 (host bias) and pressure_ops=0 (no
     * limit), which is this function's whole contract today. Anything that
     * ever exposes either must set it on BOTH legs, exactly like target_hdm:
     * a split whose two halves disagree about coherence intent is not one
     * logical request. The per-port RATE is the deliberate exception — it is
     * the one field the two legs are MEANT to differ on. */

    tgen_dual_split_cfg(&proto, addr, times, stride, &c1, &c0);
    c1.mops = mops_p1;
    c0.mops = mops_p0;

    if (tgen_reset(h))        return -1;
    if (tgen_check_ready(h))  return -1;

    /* PIN THE MODE. tgen_write_cfg_regs() below writes the whole config bank
     * EXCEPT TGEN_MODE, and MODE is sticky across tasks, across a soft reset
     * and across process exit. A leftover MODE[3] — left by any pressure run
     * that died before disarming — turns this batch into an INFINITE two-port
     * manual pressure run: the RTL accepts it, it never completes, it times out
     * looking exactly like a wedge, and the bit is still set for the retry.
     * A leftover MODE[0] (SERIALIZE) is quieter and worse: one outstanding
     * request per port collapses the aggregate to a few Mops/s while the batch
     * still reports SUCCESS and every identity still holds.
     *
     * Pinned here rather than inside tgen_write_cfg_regs(), because that helper
     * is shared with tgen_pressure_start() / tgen_active_bw_run(), which set
     * the mode deliberately and AFTER the bank. */
    if (tgen_set_mode(h, 0))  return -1;

    /* ARM POINT. It has to be here and nowhere else.
     *
     * tgen_reset() above raises global_reset_strobe, and
     * traffic_generator_axi.sv:494 folds that into bstat_disarm_strobe, which
     * zeroes the 45 counters and clears `armed` (bstat.sv:73). So a caller who
     * armed before calling this function would read an all-zero snapshot and
     * conclude neither port ever fired — silently, and on exactly the question
     * BSTAT is the only instrument able to answer. tgen_check_ready() has
     * already confirmed the reset landed, so this is the first reachable
     * instant at which an arm survives to the launch.
     *
     * Armed even when @bstat is NULL: the reset just wiped the file, so
     * leaving it disarmed would hand the next user dead counters. */
    if (tgen_bstat_arm(h)) {
        fprintf(stderr, "tgen_run_dual_split: bstat arm failed\n");
        return -1;
    }

    /* Both legs plus the start, through the shared primitive. Port 0 is
     * skipped entirely when the split left it with nothing to do — arming a
     * port for zero ops would make the controller wait on an engine that has
     * no work. */
    if (tgen_dual_launch(h, &c1, &c0, /*timeout_ms=*/0)) return -1;

    rc = tgen_wait_batch_timeout(h, out,
                                 timeout_ms ? timeout_ms : TGEN_BATCH_WAIT_MS);

    /* Shutter whatever the batch did, INCLUDING a failure. A snapshot of a
     * batch that went wrong is the most useful thing in the log: per-port
     * ar_valid/ar_stall/ar_fire separates "port 0 was never configured" from
     * "port 0 offered and the fabric refused it", and no other register can.
     *
     * BSTAT's `counting` is cleared only by an arm or a disarm, so BAT_CYCLES
     * keeps advancing from the batch's completion until this shutter lands one
     * MMIO round trip later. On a short batch that makes tgen_bstat_mops() a
     * LOWER BOUND; on a millisecond-scale stream it is noise. Size the batch
     * accordingly rather than trusting a rate from a 64-op burst. */
    if (bstat && tgen_bstat_snapshot(h, bstat, /*timeout_ms=*/10u)) {
        fprintf(stderr, "tgen_run_dual_split: bstat shutter failed — the AXI "
                        "clock domain is not advancing (a wedge), not merely a "
                        "slow batch\n");
        return -1;
    }

    return rc;
}

/* ---- convenience wrappers ----------------------------------------------- */

int tgen_run_write(tgen_handle_t *h,
                   uint64_t addr, uint64_t pat, uint64_t dpat,
                   uint32_t times, uint32_t stride, uint8_t hint4,
                   int target_hdm, tgen_status_t *out)
{
    tgen_config_t cfg = {
        .address       = addr,
        .pattern       = pat,
        .pattern_delta = dpat,
        .times         = times,
        .stride        = stride,
        .cache_hint    = hint4,
        .is_write      = 1,
        .target_hdm    = target_hdm,
    };
    return tgen_run(h, &cfg, out);
}

int tgen_run_read(tgen_handle_t *h,
                  uint64_t addr, uint32_t times, uint32_t stride,
                  uint8_t hint4, int target_hdm, tgen_status_t *out)
{
    tgen_config_t cfg = {
        .address       = addr,
        .pattern       = 0,
        .pattern_delta = 0,
        .times         = times,
        .stride        = stride,
        .cache_hint    = hint4,
        .is_write      = 0,
        .target_hdm    = target_hdm,
    };
    return tgen_run(h, &cfg, out);
}

int tgen_run_read_timed(tgen_handle_t *h, uint64_t addr, uint8_t hint4,
                        int target_hdm,
                        tgen_status_t *out, uint32_t *out_cycles)
{
    tgen_config_t cfg = {
        .address    = addr,
        .times      = 1,
        .stride     = 64,
        .cache_hint = hint4,
        .is_write   = 0,
        .target_hdm = target_hdm,
    };
    return tgen_run_timed(h, &cfg, out, out_cycles);
}

int tgen_run_write_fence_timed(tgen_handle_t *h, uint64_t addr, uint64_t pat,
                               uint8_t wr_hint, int target_hdm,
                               tgen_status_t *out, uint32_t *out_cycles)
{
    return tgen_run_write_fence_timed_wstrb(h, addr, pat, wr_hint, target_hdm,
                                            0, out, out_cycles);
}

int tgen_run_write_fence_timed_wstrb(tgen_handle_t *h, uint64_t addr,
                                     uint64_t pat, uint8_t wr_hint,
                                     int target_hdm, uint64_t wstrb,
                                     tgen_status_t *out, uint32_t *out_cycles)
{
    /* Phase 1: the user write (B fires when the DCOH commits). */
    tgen_config_t w = {
        .address = addr, .pattern = pat, .times = 1, .stride = 64,
        .cache_hint = wr_hint, .is_write = 1, .target_hdm = target_hdm,
        .wstrb = wstrb,
    };
    uint32_t c1 = 0; tgen_status_t s1 = TGEN_STATUS_INVALID;
    int rc = tgen_run_timed(h, &w, &s1, &c1);
    if (rc != 0 || s1 != TGEN_STATUS_SUCCESS) {
        if (out) *out = s1;
        if (out_cycles) *out_cycles = c1;
        return rc ? rc : -1;
    }
    /* Phase 2: Write-Barrier ext-op drains the write through the AW pipeline.
     * .wstrb is left 0 = FULL LINE on purpose, and the RTL exempts the injected
     * barrier from the mask as well: a barrier is an extended op, not a data
     * write, and masking it would change what the IP is being asked to do. */
    tgen_config_t b = {
        .address = addr, .times = 1, .stride = 0,
        .cache_hint = TGEN_HINT_EXT_BARRIER, .is_write = 1,
        .target_hdm = target_hdm,
    };
    uint32_t c2 = 0; tgen_status_t s2 = TGEN_STATUS_INVALID;
    rc = tgen_run_timed(h, &b, &s2, &c2);
    if (out) *out = (s2 == TGEN_STATUS_SUCCESS) ? s1 : s2;
    if (out_cycles) *out_cycles = c1 + c2;
    return rc;
}

int tgen_run_read_batch_timed(tgen_handle_t *h, uint64_t addr, uint32_t n,
                              uint32_t stride, uint8_t hint4, int target_hdm,
                              tgen_status_t *out, uint32_t *out_cycles)
{
    tgen_set_mode(h, TGEN_MODE_SERIALIZE);
    tgen_config_t cfg = {
        .address = addr, .times = n, .stride = stride,
        .cache_hint = hint4, .is_write = 0, .target_hdm = target_hdm,
    };
    int rc = tgen_run_timed(h, &cfg, out, out_cycles);
    tgen_set_mode(h, 0);
    return rc;
}

int tgen_run_write_fence_batch_timed(tgen_handle_t *h, uint64_t addr,
                                     uint64_t pat, uint64_t dpat, uint32_t n,
                                     uint32_t stride, uint8_t hint4,
                                     int target_hdm,
                                     tgen_status_t *out, uint32_t *out_cycles)
{
    return tgen_run_write_fence_batch_timed_wstrb(h, addr, pat, dpat, n, stride,
                                                  hint4, target_hdm, 0, out,
                                                  out_cycles);
}

/* The two batch forms differ only in the mode word, so they share one body:
 * a second copy is how the SERIALIZE bit would eventually get dropped from one
 * of them and a "plain" number would quietly become an overlapped one. */
static int tgen_run_write_batch_mode(tgen_handle_t *h, uint32_t mode,
                                     uint64_t addr, uint64_t pat, uint64_t dpat,
                                     uint32_t n, uint32_t stride, uint8_t hint4,
                                     int target_hdm, uint64_t wstrb,
                                     tgen_status_t *out, uint32_t *out_cycles)
{
    tgen_set_mode(h, mode);
    tgen_config_t cfg = {
        .address = addr, .pattern = pat, .pattern_delta = dpat,
        .times = n, .stride = stride, .cache_hint = hint4,
        .is_write = 1, .target_hdm = target_hdm, .wstrb = wstrb,
    };
    int rc = tgen_run_timed(h, &cfg, out, out_cycles);
    tgen_set_mode(h, 0);
    return rc;
}

int tgen_run_write_fence_batch_timed_wstrb(tgen_handle_t *h, uint64_t addr,
                                           uint64_t pat, uint64_t dpat,
                                           uint32_t n, uint32_t stride,
                                           uint8_t hint4, int target_hdm,
                                           uint64_t wstrb, tgen_status_t *out,
                                           uint32_t *out_cycles)
{
    return tgen_run_write_batch_mode(h,
        TGEN_MODE_SERIALIZE | TGEN_MODE_FENCE_WRITES,
        addr, pat, dpat, n, stride, hint4, target_hdm, wstrb, out, out_cycles);
}

int tgen_run_write_batch_timed_wstrb(tgen_handle_t *h, uint64_t addr,
                                     uint64_t pat, uint64_t dpat, uint32_t n,
                                     uint32_t stride, uint8_t hint4,
                                     int target_hdm, uint64_t wstrb,
                                     tgen_status_t *out, uint32_t *out_cycles)
{
    return tgen_run_write_batch_mode(h, TGEN_MODE_SERIALIZE,
        addr, pat, dpat, n, stride, hint4, target_hdm, wstrb, out, out_cycles);
}

/* ---- batch stats (BSTAT) -------------------------------------------------
 *
 * Readout frame for the 45-counter file in the AXI clock domain. The contract
 * and every trap live in the header's BSTAT block; this is the mechanics.
 */

int tgen_bstat_arm(tgen_handle_t *h)
{
    /* WRITE THE STROBE. NEVER READ-MODIFY-WRITE THIS REGISTER.
     *
     * CTRL's write side ([0] CLEAR_ARM, [1] SHUTTER) and its read side
     * ([7:0] seq, [8] pending) are two different registers that happen to
     * share an address. An RMW would feed the low two bits of the SEQUENCE
     * NUMBER back in as the two strobes — so every fourth arm would also fire
     * a shutter, latching a shadow bank from counters that were zeroed in the
     * same write. Nothing would report an error.
     *
     * The strobes are also not byteenable-masked, so a partial write that
     * excludes byte 0 still fires them; reg_wr64 is a true 64-bit store, which
     * is what makes this safe. */
    if (reg_wr64(h, TGEN_BSTAT_CTRL_REG, (uint64_t)TGEN_BSTAT_CTRL_CLEAR_ARM)) {
        fprintf(stderr, "tgen_bstat_arm: failed to write TGEN_BSTAT_CTRL_REG: %s\n",
                strerror(errno));
        return -1;
    }
    DEBUG("[tgen_bstat:dbg] armed — 45 counters zeroed; counting begins at the "
          "next task launch\n");
    return 0;
}

/* Fire the shutter and wait for it to land. Shared by tgen_bstat_snapshot()
 * (all 45 counters) and tgen_bstat_sample() (a named few): the shutter protocol
 * — read seq, strobe, poll for pending-clear AND seq-advanced — is the part
 * that is easy to get subtly wrong, so it has one home. @ctx names the caller
 * in every diagnostic. */
static int bstat_shutter_wait(tgen_handle_t *h, uint32_t timeout_ms,
                              const char *ctx)
{
    struct timespec t_start, t_now;
    uint64_t ctrl = 0;
    unsigned seq_before;

    /* Sample the sequence number BEFORE the strobe. It is the half of the
     * landed test that "pending == 0" cannot supply: pending also reads 0
     * before any shutter has ever been issued, so polling it alone would
     * accept the previous snapshot — or, on a device that never shuttered,
     * an all-zero shadow bank. */
    if (reg_rd64(h, TGEN_BSTAT_CTRL_REG, &ctrl)) {
        fprintf(stderr, "%s: failed to read TGEN_BSTAT_CTRL_REG: %s\n",
                ctx, strerror(errno));
        return -1;
    }
    seq_before = (unsigned)(ctrl & TGEN_BSTAT_CTRL_SEQ_MASK);
    if (ctrl & TGEN_BSTAT_CTRL_PENDING) {
        /* Someone else's shutter is still in flight. We own this device by the
         * one-process-per-TGEN rule, so this means either another process is
         * driving it (that combination has cost a
         * power cycle) or a previous snapshot was abandoned mid-poll. Both
         * shutters will land and ours will be second, so the readout below can
         * race onto the wrong one. Loud, but not fatal: the counters are still
         * whatever the hardware says they are. */
        DEBUG("[tgen_bstat:dbg] WARNING: a shutter was already pending on entry "
              "(ctrl=0x%016llx, seq=%u) — another user of this TGEN, or an "
              "abandoned snapshot. This readout may drain the wrong one.\n",
              (unsigned long long)ctrl, seq_before);
    }

    if (reg_wr64(h, TGEN_BSTAT_CTRL_REG, (uint64_t)TGEN_BSTAT_CTRL_SHUTTER)) {
        fprintf(stderr, "%s: failed to write SHUTTER to "
                "TGEN_BSTAT_CTRL_REG: %s\n", ctx, strerror(errno));
        return -1;
    }

    /* Poll for BOTH of the RTL's landed conditions. The strobe crosses to the
     * AXI domain through a 3FF synchronizer and the (gray-coded) sequence
     * number crosses back through another, so worst case is ~50 ns — orders of
     * magnitude below one MMIO round trip. The first read normally already
     * shows it landed; the loop exists for the wedged case. */
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    for (;;) {
        if (reg_rd64(h, TGEN_BSTAT_CTRL_REG, &ctrl)) {
            fprintf(stderr, "%s: failed to read "
                    "TGEN_BSTAT_CTRL_REG: %s\n", ctx, strerror(errno));
            return -1;
        }
        if (!(ctrl & TGEN_BSTAT_CTRL_PENDING) &&
            (unsigned)(ctrl & TGEN_BSTAT_CTRL_SEQ_MASK) != seq_before)
            break;

        clock_gettime(CLOCK_MONOTONIC, &t_now);
        long elapsed_ms = (t_now.tv_sec - t_start.tv_sec) * 1000 +
                          (t_now.tv_nsec - t_start.tv_nsec) / 1000000;
        if (elapsed_ms >= (long)timeout_ms) {
            fprintf(stderr,
                "%s: timeout after %ldms — the shutter never "
                "landed (ctrl=0x%016llx, seq was %u). The AXI clock domain is "
                "not advancing, which means the IP is wedged, not that the "
                "batch is slow. Run `sudo bin/tgen_test <BDF> --reset-only` to "
                "escalate through CXL Reset → PCIe Reset → sysfs "
                "remove+rescan.\n",
                ctx, elapsed_ms, (unsigned long long)ctrl, seq_before);
            tgen_dump_debug_regs(h, "bstat shutter timeout");
            return -1;
        }
    }
    return 0;
}

/* Read one shadow-bank counter. SEL and VAL cross the clock boundary
 * unsynchronized, which is safe only because they are quasi-static by
 * protocol: SEL is written and VAL is read in two separate MMIO transactions,
 * and the shadow cannot change without another shutter. Do not "optimize" this
 * into one access. */
static int bstat_read_one(tgen_handle_t *h, int idx, uint64_t *val,
                          const char *ctx)
{
    if (reg_wr64(h, TGEN_BSTAT_SEL_REG, (uint64_t)idx) ||
        reg_rd64(h, TGEN_BSTAT_VAL_REG, val)) {
        fprintf(stderr, "%s: failed to read counter %d: %s\n",
                ctx, idx, strerror(errno));
        return -1;
    }
    return 0;
}

int tgen_bstat_sample(tgen_handle_t *h, const int *idx, int n,
                      uint64_t *out, uint32_t timeout_ms)
{
    int i;

    if (!h || !idx || !out || n <= 0) {
        fprintf(stderr, "tgen_bstat_sample: bad arguments\n");
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (idx[i] < 0 || idx[i] >= TGEN_BSTAT_N) {
            fprintf(stderr, "tgen_bstat_sample: counter index %d out of range "
                    "[0, %d)\n", idx[i], TGEN_BSTAT_N);
            return -1;
        }
    }

    if (bstat_shutter_wait(h, timeout_ms, "tgen_bstat_sample")) return -1;

    for (i = 0; i < n; i++)
        if (bstat_read_one(h, idx[i], &out[i], "tgen_bstat_sample")) return -1;

    return 0;
}

int tgen_bstat_snapshot(tgen_handle_t *h, tgen_bstat_t *out,
                        uint32_t timeout_ms)
{
    uint64_t ctrl = 0;
    int i;

    if (!out) {
        fprintf(stderr, "tgen_bstat_snapshot: out must not be NULL\n");
        return -1;
    }

    if (bstat_shutter_wait(h, timeout_ms, "tgen_bstat_snapshot")) return -1;

    for (i = 0; i < TGEN_BSTAT_N; i++)
        if (bstat_read_one(h, i, &out->c[i], "tgen_bstat_snapshot")) return -1;

    (void)reg_rd64(h, TGEN_BSTAT_CTRL_REG, &ctrl);   /* seq, for the log only */
    DEBUG("[tgen_bstat:dbg] snapshot seq=%u: cycles=%llu busy=%llu tasks=%llu "
          "issued=%llu done=%llu (%.1f Mops/s)\n",
          (unsigned)(ctrl & TGEN_BSTAT_CTRL_SEQ_MASK),
          (unsigned long long)out->c[TGEN_BSTAT_BAT_CYCLES],
          (unsigned long long)out->c[TGEN_BSTAT_BAT_BUSY_CYCLES],
          (unsigned long long)out->c[TGEN_BSTAT_BAT_TASKS_DONE],
          (unsigned long long)out->c[TGEN_BSTAT_BAT_OPS_ISSUED],
          (unsigned long long)out->c[TGEN_BSTAT_BAT_OPS_DONE],
          tgen_bstat_mops(out));
    return 0;
}

int tgen_bstat_check_identities(const tgen_bstat_t *b, char *why, size_t why_len)
{
    /* Channel labels in the RTL's bank order — index by tgen_bstat_ch_t. */
    static const char *const ch_name[TGEN_BSTAT_CH_N] = {
        "AR", "AW", "W", "R", "B"
    };
    uint64_t ar_fire = 0, aw_fire = 0, r_fire = 0, b_fire = 0;
    uint64_t resid;
    int p, c;

#define BSTAT_FAIL(...)                                        \
    do {                                                       \
        if (why && why_len) snprintf(why, why_len, __VA_ARGS__);\
        return -1;                                             \
    } while (0)

    if (why && why_len) why[0] = '\0';
    if (!b) BSTAT_FAIL("no snapshot");

    /* 1. Per-channel handshake decomposition. The RTL counts valid, then
     *    valid&&!ready, then valid&&ready, on the same cycle from the same
     *    wires, so this is exact. A break here means a torn readout — the only
     *    way to get one is a second shutter landing between two VAL reads. */
    for (p = 1; p >= 0; p--) {
        for (c = 0; c < TGEN_BSTAT_CH_N; c++) {
            uint64_t v = tgen_bstat_ch(b, p, (tgen_bstat_ch_t)c, TGEN_BSTAT_VALID);
            uint64_t s = tgen_bstat_ch(b, p, (tgen_bstat_ch_t)c, TGEN_BSTAT_STALL);
            uint64_t f = tgen_bstat_ch(b, p, (tgen_bstat_ch_t)c, TGEN_BSTAT_FIRE);
            if (v != s + f)
                BSTAT_FAIL("P%d %s: valid=%llu != stall=%llu + fire=%llu (=%llu)",
                           p, ch_name[c], (unsigned long long)v,
                           (unsigned long long)s, (unsigned long long)f,
                           (unsigned long long)(s + f));
        }
        ar_fire += tgen_bstat_ch(b, p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        aw_fire += tgen_bstat_ch(b, p, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE);
        r_fire  += tgen_bstat_ch(b, p, TGEN_BSTAT_CH_R,  TGEN_BSTAT_FIRE);
        b_fire  += tgen_bstat_ch(b, p, TGEN_BSTAT_CH_B,  TGEN_BSTAT_FIRE);
    }

    /* 2. FSM residency is one-hot at the CONTROLLER level (idle is defined as
     *    "not exec, not wait, not push"), and all five counters advance inside
     *    the same `if (counting)`, so the four buckets tile BAT_CYCLES
     *    exactly. */
    resid = b->c[TGEN_BSTAT_ST_IDLE_CYCLES] + b->c[TGEN_BSTAT_ST_EXEC_CYCLES]
          + b->c[TGEN_BSTAT_ST_WAIT_CYCLES] + b->c[TGEN_BSTAT_ST_PUSH_CYCLES];
    if (resid != b->c[TGEN_BSTAT_BAT_CYCLES])
        BSTAT_FAIL("residency: idle=%llu + exec=%llu + wait=%llu + push=%llu "
                   "= %llu != bat_cycles=%llu",
                   (unsigned long long)b->c[TGEN_BSTAT_ST_IDLE_CYCLES],
                   (unsigned long long)b->c[TGEN_BSTAT_ST_EXEC_CYCLES],
                   (unsigned long long)b->c[TGEN_BSTAT_ST_WAIT_CYCLES],
                   (unsigned long long)b->c[TGEN_BSTAT_ST_PUSH_CYCLES],
                   (unsigned long long)resid,
                   (unsigned long long)b->c[TGEN_BSTAT_BAT_CYCLES]);

    /* 3. BUSY is literally !idle, so it is the same partition minus one term. */
    resid = b->c[TGEN_BSTAT_ST_EXEC_CYCLES] + b->c[TGEN_BSTAT_ST_WAIT_CYCLES]
          + b->c[TGEN_BSTAT_ST_PUSH_CYCLES];
    if (resid != b->c[TGEN_BSTAT_BAT_BUSY_CYCLES])
        BSTAT_FAIL("busy: exec+wait+push=%llu != bat_busy_cycles=%llu",
                   (unsigned long long)resid,
                   (unsigned long long)b->c[TGEN_BSTAT_BAT_BUSY_CYCLES]);

    /* 4. BOUNDS, NOT AN EQUALITY, on ops_issued. BAT_OPS_ISSUED excludes fence
     *    barrier AWs; the channel bank's AW_FIRE counts them. Under
     *    TGEN_MODE_FENCE_WRITES the gap is exactly one per injected barrier and
     *    is correct. AR fires are never excluded, which is what makes the lower
     *    bound tight. */
    if (b->c[TGEN_BSTAT_BAT_OPS_ISSUED] < ar_fire ||
        b->c[TGEN_BSTAT_BAT_OPS_ISSUED] > ar_fire + aw_fire)
        BSTAT_FAIL("ops_issued=%llu outside [ar_fire=%llu, ar_fire+aw_fire=%llu]",
                   (unsigned long long)b->c[TGEN_BSTAT_BAT_OPS_ISSUED],
                   (unsigned long long)ar_fire,
                   (unsigned long long)(ar_fire + aw_fire));

    /* 5. Upper bound only on ops_done. It counts R fires QUALIFIED BY RLAST
     *    plus non-barrier B fires, while the bank's R_FIRE ignores rlast and
     *    B_FIRE includes the barrier's B. There is no lower bound worth
     *    asserting: both exclusions are invisible from the host side. */
    if (b->c[TGEN_BSTAT_BAT_OPS_DONE] > r_fire + b_fire)
        BSTAT_FAIL("ops_done=%llu > r_fire+b_fire=%llu",
                   (unsigned long long)b->c[TGEN_BSTAT_BAT_OPS_DONE],
                   (unsigned long long)(r_fire + b_fire));

    /* 6. The sticky flag. It fires when a response arrived for a request the
     *    counters never saw issue — a late response landing after a re-arm
     *    zeroed the in-flight counter. Every occupancy and Little's-law figure
     *    in the snapshot is then garbage, so it voids the whole row. */
    if (b->c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] != 0)
        BSTAT_FAIL("inflight_underflow set — rd/wr occupancy and every "
                   "Little's-law figure in this batch are void");

    /* 7. NOT an RTL identity: the empty-batch guard, and it goes LAST so that
     *    a real inconsistency is reported in preference to it. An all-zero
     *    snapshot passes every check above vacuously, and that is exactly what
     *    a batch wiped by a CLST global START, or armed and never launched,
     *    looks like. Reporting it as "all identities pass, 0.0 Mops/s" is how
     *    an empty row gets published. */
    if (b->c[TGEN_BSTAT_BAT_CYCLES] == 0)
        BSTAT_FAIL("bat_cycles=0 — the counters never counted: either nothing "
                   "was launched after tgen_bstat_arm(), or a CLST global "
                   "START disarmed them (arm AFTER starting the trace)");

#undef BSTAT_FAIL
    return 0;
}

tgen_p0_verdict_t tgen_bstat_p0_engaged(const tgen_bstat_t *b,
                                        char *why, size_t why_len)
{
    uint64_t v, s, f;
    int ch;
    const char *chn;

    if (why && why_len) why[0] = '\0';
    if (!b) {
        if (why && why_len)
            snprintf(why, why_len, "no snapshot");
        return TGEN_P0_NEVER_OFFERED;
    }

    /* PICK THE CHANNEL THE BATCH ACTUALLY USED. A read batch offers on AR and
     * never on AW; a write batch offers on AW and never on AR. Reading AR
     * unconditionally — which this function used to do — makes EVERY write row
     * report "port 0 never offered a request … discard the row", which is the
     * loudest verdict it has and the exact opposite of the truth: the first
     * two-port write measured on this platform fired 262144 AW on each port
     * with cas_wr at 1.00/op while being reported as a configuration bug.
     *
     * PORT 0'S OWN CHANNELS DECIDE, and this is not circular. The question is
     * "did port 0 fire", and the answer is still v == 0 when port 0 offered on
     * NEITHER channel — that case is unchanged and still reads as the
     * configuration bug. All this picks is WHICH channel to quote when port 0
     * did offer somewhere.
     *
     * It has to be port 0's own, because the two engines no longer have to run
     * the same direction: bw_dev_cfg_t.p0_own_dir gives port 0 its own, so a
     * mixed read/write row has port 1 on AR and port 0 on AW. Inferring the
     * channel from port 1 there reads port 0's idle AR bank and reports the
     * loudest verdict it has for a row in which port 0 fired every one of its
     * requests. Port 1 remains the fallback for the message when port 0 is
     * silent on both. */
    ch = tgen_bstat_ch(b, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)
       ? TGEN_BSTAT_CH_AR
       : (tgen_bstat_ch(b, 0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)
          ? TGEN_BSTAT_CH_AW
          : (tgen_bstat_ch(b, 1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)
             ? TGEN_BSTAT_CH_AW : TGEN_BSTAT_CH_AR));
    chn = (ch == TGEN_BSTAT_CH_AW) ? "AW" : "AR";

    v = tgen_bstat_ch(b, 0, ch, TGEN_BSTAT_VALID);
    s = tgen_bstat_ch(b, 0, ch, TGEN_BSTAT_STALL);
    f = tgen_bstat_ch(b, 0, ch, TGEN_BSTAT_FIRE);

    /* Nothing was offered. The RTL cannot produce this while port 0 is running
     * — a started engine asserts arvalid — so it means the port was never
     * armed or never started, which is a HOST/RTL configuration bug and not a
     * statement about the CXL IP. Said in exactly those words, because the
     * whole point of this function is that the alternative reading (below)
     * looks identical in every other check. */
    if (v == 0) {
        if (why && why_len)
            snprintf(why, why_len,
                     "P0 %s valid=0 — port 0 never offered a request. This is "
                     "a host/RTL CONFIGURATION BUG (no CONFIG_P0, or no "
                     "START_BOTH), NOT a hardware result: discard the row, do "
                     "not read it as the IP refusing", chn);
        return TGEN_P0_NEVER_OFFERED;
    }

    /* Offered, and (near) nothing was accepted. Comparison is done as
     * f*DEN < v*NUM to keep it in integers; both sides are well inside 64 bits
     * for any window the 400 MHz counters can produce. */
    if (f * (uint64_t)TGEN_P0_FIRE_FLOOR_DEN
        < v * (uint64_t)TGEN_P0_FIRE_FLOOR_NUM) {
        if (why && why_len)
            snprintf(why, why_len,
                     "P0 %s valid=%llu stall=%llu fire=%llu — port 0 offered "
                     "and was refused downstream (<%u/%u accepted). This is a "
                     "FINDING about the CXL IP / DCOH, not an error: report "
                     "it, do not discard the row",
                     chn, (unsigned long long)v, (unsigned long long)s,
                     (unsigned long long)f,
                     TGEN_P0_FIRE_FLOOR_NUM, TGEN_P0_FIRE_FLOOR_DEN);
        return TGEN_P0_REFUSED_DOWNSTREAM;
    }

    if (why && why_len)
        snprintf(why, why_len,
                 "P0 %s valid=%llu stall=%llu fire=%llu — port 0 offered and "
                 "was accepted; the stall fraction is a bandwidth reading, not "
                 "an engagement one",
                 chn, (unsigned long long)v, (unsigned long long)s,
                 (unsigned long long)f);
    return TGEN_P0_ENGAGED;
}

/* ---- active-set pressure (fpga_spec §4.12) -------------------------------
 *
 * The contract — the two shapes, the ceiling, the leak rule, why a refusal is
 * safe — lives in the header's pressure block. This is the mechanics, plus one
 * rule repeated here because it dictates the shape of every function below:
 *
 *   ONCE tgen_set_mode(TGEN_MODE_PRESSURE) HAS BEEN ISSUED, NO PATH MAY RETURN
 *   WITHOUT pressure_disarm().
 *
 * TGEN_MODE, TGEN_RATE and TGEN_PRESSURE_OPS are all sticky across tasks,
 * across soft reset and across process exit, so a leaked one does its damage to
 * the NEXT experiment — possibly in another process, possibly days later. Each
 * function is therefore written with the arm point marked, and every return
 * after it goes through the disarm.
 *
 * The manual shape adds a second half to that rule, because it is the one call
 * here that outlives itself: a return-path guarantee says nothing about a
 * process that never returns. See the owner-death guard below.
 */

/* CLOCK_MONOTONIC in milliseconds. The pressure ceiling is a wall-clock rule
 * about a hardware counter's wrap, so it wants wall time, not the TSC:
 * plat_timer's rdtscp path needs calibration and a pinned CPU, and this driver
 * has neither. The rest of this file times its polls the same way inline; this
 * is the one place the value has to survive across calls. */
/* Derived from mono_us() above rather than reading the clock a second time --
 * one monotonic reader in this file, not two that could drift on which clock
 * id they name. */
static uint64_t mono_ms(void)
{
    return mono_us() / 1000ull;
}

/* ---- the owner-death guard -----------------------------------------------
 *
 * A RETURN-PATH GUARANTEE CANNOT COVER A PROCESS THAT NEVER RETURNS.
 *
 * tgen_pressure_start() is the only call in this driver that leaves the
 * hardware working after it returns. Every return path below clears the sticky
 * registers, and that is still only half the guarantee: a Ctrl-C, a sweeper's
 * SIGTERM, or a segfault in the caller's own workload code between the start
 * and the stop kills the process with the generator streaming and TGEN_MODE
 * bit 3 set. The next process — possibly another session, possibly days later
 * — then has its ordinary batch reinterpreted as an infinite pressure run, and
 * no software reset clears that bit (the sticky-bit
 * rule in the header).
 *
 * So the start installs this guard and the stop removes it. A library that
 * installs signal handlers is a surprise, which is why it is documented in the
 * header as an explicit property of tgen_pressure_start() rather than left to
 * be discovered.
 *
 * ASYNC-SIGNAL-SAFETY. The handler does three volatile stores through the
 * mapped BAR (avmm_mem_write64 is a volatile store and nothing else), one
 * write(2), one sigaction(2) and one raise(3) — every one of them on POSIX's
 * async-signal-safe list. No malloc, no stdio, no locks.
 *
 * It re-raises after restoring the previous disposition, so the process's exit
 * status and any core dump are exactly what they would have been. The guard's
 * job is to clear three registers on the way out, not to change what the
 * signal means.
 */

/* The handle with a live manual pressure run, or NULL. A file-static rather
 * than a handle field because a signal handler takes no argument, and one
 * static is sound here for the same reason the whole TGEN API is: the device
 * is a singleton and two processes on it is a power-cycle-only failure. */
static tgen_handle_t *g_press_guard_h;

static const int press_guard_sigs[] = {
    /* "the operator, or something above us, asked this process to stop" */
    SIGINT, SIGTERM, SIGHUP, SIGQUIT,
    /* "this process is dying on a fault". Caught too, because the caller's
     * victim/antagonist workload runs between the start and the stop, and a
     * crash there is exactly the case that leaves the device issuing. */
    SIGSEGV, SIGBUS, SIGABRT,
};
#define PRESS_GUARD_NSIG \
    ((int)(sizeof press_guard_sigs / sizeof press_guard_sigs[0]))

static struct sigaction press_guard_prev[PRESS_GUARD_NSIG];
static int              press_guard_installed;   /* handlers are in place     */
static int              press_guard_atexit_done; /* atexit() cannot be undone */

/* Restore the dispositions we replaced. Idempotent. */
static void press_guard_restore_sigs(void)
{
    int i;

    if (!press_guard_installed)
        return;
    press_guard_installed = 0;
    for (i = 0; i < PRESS_GUARD_NSIG; i++)
        (void)sigaction(press_guard_sigs[i], &press_guard_prev[i], NULL);
}

/* The register writes, and nothing else. Shared by the signal handler and the
 * atexit hook, so it must stay async-signal-safe: no stdio, no allocation.
 * Errors are unreportable from here and are ignored on purpose — a
 * best-effort write is strictly better than none.
 *
 * BOTH walker banks are cleared too, even though this guard exists for
 * pressure runs: the config bank a pressure task programs now includes
 * TGEN_WALK_CTRL, and it is the one sticky register whose leak is silent in
 * the next process rather than loud. */
static void press_guard_clear_regs(void)
{
    tgen_handle_t *h = g_press_guard_h;

    if (!h)
        return;
    g_press_guard_h = NULL;      /* first, so a second signal is a no-op */
    (void)avmm_mem_write64(&h->mem, (off_t)TGEN_MODE_REG,         0ull);
    (void)avmm_mem_write64(&h->mem, (off_t)TGEN_RATE_REG,         0ull);
    (void)avmm_mem_write64(&h->mem, (off_t)TGEN_PRESSURE_OPS_REG, 0ull);
    (void)avmm_mem_write64(&h->mem, (off_t)TGEN_WALK_CTRL_REG(1), 0ull);
    (void)avmm_mem_write64(&h->mem, (off_t)TGEN_WALK_CTRL_REG(0), 0ull);
    h->pressure_active = 0;
}

static void press_guard_signal(int sig)
{
    static const char msg[] =
        "\ntgen_pressure: dying with a manual pressure run live — cleared "
        "TGEN_MODE / TGEN_RATE / TGEN_PRESSURE_OPS on the way out. The device "
        "is no longer in pressure mode; it may still hold an un-ACKed "
        "completion, so run `sudo python3 scripts/dev_ready.py` before the "
        "next experiment.\n";

    press_guard_clear_regs();
    (void)!write(STDERR_FILENO, msg, sizeof msg - 1);

    press_guard_restore_sigs();
    raise(sig);
}

static void press_guard_atexit(void)
{
    if (!g_press_guard_h)
        return;
    press_guard_clear_regs();
    /* An atexit hook is ordinary context, so stdio is fine here. */
    fprintf(stderr, "tgen_pressure: the process is exiting with a manual "
            "pressure run still open. Cleared TGEN_MODE / TGEN_RATE / "
            "TGEN_PRESSURE_OPS, but NOT the run itself — call "
            "tgen_pressure_stop() instead of relying on this.\n");
}

/* Take ownership of the guard for @h. Called at the arm point of a manual run,
 * before the launch write, so there is no instant at which the device is
 * issuing and the guard is not installed. */
static void pressure_guard_arm(tgen_handle_t *h)
{
    struct sigaction sa;
    int i;

    if (g_press_guard_h && g_press_guard_h != h)
        fprintf(stderr, "tgen_pressure: WARNING — a manual pressure run is "
                "already guarded on a DIFFERENT handle in this process. Two "
                "handles on one TGEN is the failure that costs a power cycle; "
                "the guard now follows the new "
                "handle and the old one is unprotected.\n");
    g_press_guard_h = h;

    if (!press_guard_atexit_done) {
        press_guard_atexit_done = 1;   /* set first: atexit cannot be undone,
                                        * so a failed registration must not be
                                        * retried on every start */
        (void)atexit(press_guard_atexit);
    }

    if (press_guard_installed)
        return;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = press_guard_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;               /* NOT SA_RESTART: we re-raise and die     */

    for (i = 0; i < PRESS_GUARD_NSIG; i++)
        if (sigaction(press_guard_sigs[i], &sa, &press_guard_prev[i]) != 0)
            fprintf(stderr, "tgen_pressure: could not install the owner-death "
                    "guard for signal %d (%s). If this process dies on it, "
                    "TGEN_MODE bit 3 will be left set for the next one.\n",
                    press_guard_sigs[i], strerror(errno));
    press_guard_installed = 1;
}

/* Give the guard up. Safe to call when it was never armed, and when @h is not
 * the guarded handle — in which case the other handle keeps its guard. */
static void pressure_guard_release(tgen_handle_t *h)
{
    if (g_press_guard_h != h)
        return;
    g_press_guard_h = NULL;
    press_guard_restore_sigs();
}

/* Clear ALL THREE sticky registers a pressure launch programs, and close the
 * session. THE SINGLE POINT EVERY PRESSURE RETURN PATH GOES THROUGH.
 *
 * The list is three long, not two. TGEN_RATE is written by both launch paths
 * (from tgen_pressure_cfg_t.mops) and is cleared by no reset the host can
 * issue: traffic_generator_csr.sv:231 zeroes cfg_rate_inc only on the hard
 * !reset_n branch. And traffic_generator_engine.sv computes
 * `pace_off = (cfg_rate_inc == '0)` with no mode qualifier, so a cap left
 * behind by a paced pressure run throttles ORDINARY tasks too — silently, with
 * a perfectly self-consistent completion and a bandwidth number that is simply
 * too low. It is the quietest of the three and therefore the most dangerous.
 *
 * @ctx names the caller's situation and appears in the failure message only.
 * Never early-returns: a failed write of one register must not stop the other
 * two being attempted, because the failure modes are independent.
 *
 * The session is closed even when the register writes fail. Leaving
 * pressure_active set would block tgen_pressure_stop()'s recovery path, which
 * is the very thing a caller would reach for next. */
static int pressure_disarm(tgen_handle_t *h, const char *ctx)
{
    int rc = 0;

    /* MODE first. It is the register that decides how the next launch is
     * INTERPRETED; the other two are inert while bit 3 is clear. Clearing in
     * this order means there is no instant at which a half-disarmed device
     * could accept a launch with the wrong meaning. */
    if (tgen_set_mode(h, 0))
        rc = -1;
    if (reg_wr64(h, TGEN_RATE_REG, 0ull)) {
        fprintf(stderr, "tgen_pressure: failed to clear TGEN_RATE (%s): %s\n",
                ctx, strerror(errno));
        rc = -1;
    }
    if (reg_wr64(h, TGEN_PRESSURE_OPS_REG, 0ull)) {
        fprintf(stderr, "tgen_pressure: failed to clear TGEN_PRESSURE_OPS "
                "(%s): %s\n", ctx, strerror(errno));
        rc = -1;
    }
    /* Fourth sticky group. A pressure launch programs the walker bank through
     * tgen_write_cfg_regs() like any other task, so the disarm list has to
     * cover it or a walking antagonist leaves walk_en behind. */
    if (tgen_walk_disarm(h)) {
        fprintf(stderr, "tgen_pressure: failed to clear TGEN_WALK_CTRL "
                "(%s): %s\n", ctx, strerror(errno));
        rc = -1;
    }
    /* Fifth sticky group, for the same reason: any task can arm a byte strobe,
     * and a leaked one turns the next full-line write into a partial one that
     * still reports SUCCESS. On an image without the bank this write is
     * dropped, which is harmless — all-ones is what such an image drives. */
    if (tgen_pw_disarm(h)) {
        fprintf(stderr, "tgen_pressure: failed to clear TGEN_PW_WSTRB "
                "(%s): %s\n", ctx, strerror(errno));
        rc = -1;
    }

    h->pressure_active  = 0;
    h->pressure_t0_ms   = 0;
    h->pressure_max_ms  = 0;
    pressure_guard_release(h);

    if (rc)
        fprintf(stderr, "tgen_pressure: DISARM FAILED (%s) — TGEN_MODE bit 3, "
                "TGEN_RATE and/or TGEN_PRESSURE_OPS may still be programmed on "
                "this device. All three are sticky across soft reset and across "
                "process exit, so the next ordinary batch will either run "
                "forever (MODE[3] with PRESSURE_OPS=0), be refused, or be "
                "silently rate-capped. Clear them by hand: 64-bit write of 0 to "
                "BAR2 offsets 0x%04x (TGEN_MODE_REG), 0x%04x (TGEN_RATE_REG), "
                "0x%04x (TGEN_PRESSURE_OPS_REG), 0x%04x and 0x%04x "
                "(TGEN_WALK_CTRL, both banks).\n",
                ctx, (unsigned)TGEN_MODE_REG, (unsigned)TGEN_RATE_REG,
                (unsigned)TGEN_PRESSURE_OPS_REG,
                (unsigned)TGEN_WALK_CTRL_REG(1),
                (unsigned)TGEN_WALK_CTRL_REG(0));
    return rc;
}

int tgen_pressure_disarm(tgen_handle_t *h)
{
    if (!h) {
        fprintf(stderr, "tgen_pressure_disarm: handle must not be NULL\n");
        return -1;
    }
    return pressure_disarm(h, "tgen_pressure_disarm");
}

int tgen_pressure_validate(const tgen_pressure_cfg_t *c, uint32_t mode,
                           char *why, size_t why_len)
{
    uint64_t span;

#define PRESS_BAD(...)                                          \
    do {                                                        \
        if (why && why_len) snprintf(why, why_len, __VA_ARGS__);\
        return -1;                                              \
    } while (0)

    if (why && why_len) why[0] = '\0';
    if (!c) PRESS_BAD("no pressure config");

    /* ---- the RTL guard, term for term ----------------------------------
     * traffic_generator_pkg.sv: tgen_pressure_launch_bad(). Order follows the
     * RTL's so the two can be diffed by eye. */

    /* Not an RTL refusal — the RTL simply returns "good" for any launch with
     * bit 3 clear. But then TGEN_TIMES means an OP COUNT again, so a caller
     * who thought it was passing an active set would get n_addrs reads and a
     * completion, which looks like success. Catch it here. */
    if (!(mode & TGEN_MODE_PRESSURE))
        PRESS_BAD("mode 0x%x does not set TGEN_MODE_PRESSURE (bit 3): the "
                  "hardware would run an ORDINARY task in which n_addrs=%u is "
                  "an op count, not an active-set size",
                  (unsigned)mode, c->n_addrs);

    if (c->n_addrs == 0)
        PRESS_BAD("n_addrs is 0: an empty active set has nothing to re-read "
                  "(RTL refuses TIMES==0)");

    if (c->stride == 0)
        PRESS_BAD("stride is 0: every op would hammer the one line at the "
                  "base (RTL refuses stride==0)");

    if (c->stride & 63u)
        PRESS_BAD("stride %u is not 64-byte aligned: pressure walks cache "
                  "lines, not bytes (RTL refuses stride[5:0]!=0)", c->stride);

    /* The four hint bits above [3:0]. Checked individually, and BEFORE the
     * range test, because each is a different mistake and deserves its own
     * name. Note this is stricter than the hardware: tgen_pack_hint_reg()
     * masks the caller's hint to [3:0], so these bits never reach the register
     * and the RTL would not refuse them — it would silently run something
     * else. The struct has no member for any of them precisely because none is
     * legal here. */
    if (c->hint4 & TGEN_HINT_WRITE_BIT)
        PRESS_BAD("hint4 0x%x sets the write bit (0x%x): pressure is READ-ONLY "
                  "(RTL refuses cache_hint[4])",
                  (unsigned)c->hint4, (unsigned)TGEN_HINT_WRITE_BIT);
    if (c->hint4 & TGEN_HINT_FOLLOWUP_RD_BIT)
        PRESS_BAD("hint4 0x%x sets the follow-up-read bit (0x%x): a wrapping "
                  "active set has no single op to follow "
                  "(RTL refuses cache_hint[5])",
                  (unsigned)c->hint4, (unsigned)TGEN_HINT_FOLLOWUP_RD_BIT);
    if (c->hint4 & TGEN_HINT_TARGET_HDM_BIT)
        PRESS_BAD("hint4 0x%x sets target_hdm (0x%x): pressure is "
                  "host-attached memory only (RTL refuses cache_hint[6])",
                  (unsigned)c->hint4, (unsigned)TGEN_HINT_TARGET_HDM_BIT);
    if (c->hint4 & TGEN_HINT_D2H_BYPASS_BIT)
        PRESS_BAD("hint4 0x%x sets d2h_bypass (0x%x): device bias is HDM-only "
                  "and pressure is host-attached (RTL refuses cache_hint[7])",
                  (unsigned)c->hint4, (unsigned)TGEN_HINT_D2H_BYPASS_BIT);

    if (c->hint4 > TGEN_HINT_RD_OWNED)
        PRESS_BAD("hint4 0x%x is not a read hint: pressure accepts only "
                  "RD_NC(0x%x), RD_SHARED(0x%x) or RD_OWNED(0x%x) "
                  "(RTL refuses cache_hint[3:0] > 2)",
                  (unsigned)c->hint4, (unsigned)TGEN_HINT_RD_NC,
                  (unsigned)TGEN_HINT_RD_SHARED, (unsigned)TGEN_HINT_RD_OWNED);

    if (mode & TGEN_MODE_SERIALIZE)
        PRESS_BAD("mode 0x%x sets TGEN_MODE_SERIALIZE (bit 0): pressure needs "
                  "open-loop overlap to be a load at all, and MODE is sticky "
                  "— this is usually a leftover from another run",
                  (unsigned)mode);
    if (mode & TGEN_MODE_FENCE_WRITES)
        PRESS_BAD("mode 0x%x sets TGEN_MODE_FENCE_WRITES (bit 1): a write-only "
                  "mode, and pressure is read-only", (unsigned)mode);
    if (mode & TGEN_MODE_RETIRED)
        PRESS_BAD("mode 0x%x sets the RETIRED bit 2 (was dual_port_en): the "
                  "RTL refuses it here so it cannot quietly acquire a second "
                  "meaning by being ignored", (unsigned)mode);
    if (mode & ~(uint32_t)TGEN_MODE_ALL)
        PRESS_BAD("mode 0x%x has bits above [3:0]: TGEN_MODE is 4 bits wide and "
                  "the CSR masks the write, so those bits would be dropped "
                  "silently rather than refused", (unsigned)mode);

    /* The RTL also refuses a pressure launch while the unified trace is
     * running. That state lives in the CLST monitor and is unreachable from a
     * pure function — see the header. It is the one term missing here. */

    /* ---- host-only rules the RTL cannot see ----------------------------- */

    if (c->base & 63ull)
        PRESS_BAD("HOST-ONLY: base 0x%llx is not 64-byte aligned. The RTL does "
                  "not check this, but every address in the walk inherits the "
                  "misalignment and none of them names a cache line",
                  (unsigned long long)c->base);

    span = (uint64_t)(c->n_addrs - 1u) * (uint64_t)c->stride;
    if (c->base > UINT64_MAX - span)
        PRESS_BAD("HOST-ONLY: base 0x%llx + span 0x%llx (%u lines x stride %u) "
                  "wraps the 64-bit address space; the tail of the active set "
                  "would land on physical addresses you did not allocate",
                  (unsigned long long)c->base, (unsigned long long)span,
                  c->n_addrs, c->stride);

    /* Written as !(>=) so a NaN fails too — a NaN would otherwise slip through
     * tgen_rate_inc_from_mops()'s (mops > 0.0) test and program "unpaced". */
    if (!(c->mops >= 0.0))
        PRESS_BAD("HOST-ONLY: mops %g is negative or NaN; 0 means unpaced",
                  c->mops);

    /* THE DURATION CEILING, CHECKED BEFORE THE DEVICE TIME IS SPENT.
     *
     * This is the one host-only row that is about the run rather than the
     * active set, and it is here — in the pure function every launch path
     * calls first — precisely so that an out-of-contract window is refused
     * before the launch write instead of reported after it. 0 is refused
     * rather than defaulted: a caller who never thought about the duration
     * should find out at validate time, not inherit a number nobody chose. */
    if (c->max_ms == 0)
        PRESS_BAD("HOST-ONLY: max_ms is 0. A pressure run must declare its own "
                  "duration ceiling (1..%u ms) — it is what tgen_pressure_stop() "
                  "judges the run against, and what a finite budget is admitted "
                  "against. There is no default", TGEN_PRESSURE_MAX_MS);
    if (c->max_ms > TGEN_PRESSURE_MAX_MS)
        PRESS_BAD("HOST-ONLY: max_ms %u is above the %u ms ceiling. The "
                  "engine's req_counter / resp_counter / task_cycle_counter are "
                  "32-bit and wrap at ~10.7 s at 400 Mops/s, silently — a "
                  "wrapped counter reads exactly like a small one. The ceiling "
                  "is half of that wrap", c->max_ms, TGEN_PRESSURE_MAX_MS);

#undef PRESS_BAD
    return 0;
}

/* Fill the task config for one active set. Shared by both launch paths so the
 * manual and finite shapes cannot describe the same active set differently.
 * is_write / do_followup_rd / target_hdm / d2h_bypass all stay 0 — the pressure
 * guard refuses every one of them, which is why tgen_pressure_cfg_t has no
 * member that could set one. */
/* NOTE FOR WHOEVER TEACHES PRESSURE TO WALK. The memset leaves cfg->walk.en
 * at 0, so tgen_walk_arm() only writes CTRL = 0 and never reads TGEN_MODE.
 * That matters, because tgen_pressure_start() and tgen_active_bw_run() write
 * the config bank BEFORE tgen_set_mode(TGEN_MODE_PRESSURE): a walking
 * pressure task armed through this path would have its guard validated
 * against the mode word from BEFORE bit 3 was set, and the "shadow under
 * manual pressure never terminates" row would not fire. Adding a walk field
 * to tgen_pressure_cfg_t therefore also means moving the tgen_set_mode() call
 * ahead of the tgen_write_cfg_regs() call in both functions. */
static void pressure_fill_cfg(tgen_config_t *cfg, const tgen_pressure_cfg_t *c,
                              uint32_t pressure_ops)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->address      = c->base;
    cfg->times        = c->n_addrs;   /* the ACTIVE-SET SIZE in this mode */
    cfg->stride       = c->stride;
    cfg->cache_hint   = c->hint4;
    cfg->pressure_ops = pressure_ops;
    cfg->mops         = c->mops;      /* rides tgen_write_cfg_regs, so the cap
                                       * is part of the task rather than a
                                       * separate write the disarm has to
                                       * remember to undo */
}

int tgen_pressure_start(tgen_handle_t *h, const tgen_pressure_cfg_t *c)
{
    char          why[224];
    tgen_config_t cfg;
    uint64_t      modev = 0, done = 0;
    tgen_status_t st;

    if (!h || !c) {
        fprintf(stderr, "tgen_pressure_start: handle and config must not be "
                "NULL\n");
        return -1;
    }

    /* Refuse rather than orphan. A second start would launch over a run this
     * handle still owns: the new arm wipes the first run's BSTAT window, and
     * the stop path would then credit the second run's ops to the first run's
     * start time. */
    if (h->pressure_active) {
        fprintf(stderr, "tgen_pressure_start: a pressure run is already open on "
                "this handle (started %llu ms ago). Call tgen_pressure_stop() "
                "before starting another.\n",
                (unsigned long long)(mono_ms() - h->pressure_t0_ms));
        return -1;
    }

    if (tgen_pressure_validate(c, TGEN_MODE_PRESSURE, why, sizeof(why))) {
        fprintf(stderr, "tgen_pressure_start: refused host-side, nothing was "
                "written: %s\n", why);
        return -1;
    }

    /* Everything from here to the tgen_set_mode() below leaves the device the
     * way it was found, so these early returns have nothing to disarm. */
    if (tgen_reset(h))       return -1;
    if (tgen_check_ready(h)) return -1;

    /* ==================== ARM POINT ====================================
     * Every return below this line goes through pressure_disarm(), which also
     * releases the owner-death guard installed further down.
     *
     * The arm point is HERE, at the config-bank write, not at the set_mode
     * below — because TGEN_RATE is written from cfg.mops by that write and is
     * itself a sticky register. Returning between the two would leave a cap
     * programmed that no later ordinary task asked for. (It could no longer
     * silently throttle one, since every launch path now writes TGEN_RATE from
     * its own config — but leaving one behind means the invariant has to be
     * re-argued by the next reader, and this is the file that argues it.) */

    /* THE OWNER-DEATH GUARD GOES UP FIRST, before the first sticky write and
     * long before the launch. Installing it early costs nothing — with nothing
     * running, its three register writes are exactly the disarm this path would
     * have done anyway — and it means there is no instant at which a sticky
     * register is programmed and the guard is not in place. */
    pressure_guard_arm(h);

    /* One write of the whole config bank, TGEN_RATE and TGEN_PRESSURE_OPS
     * included. They used to be two calls in a load-bearing order; now they are
     * fields of the task, which is what makes the disarm's register list
     * complete by construction rather than by remembering. */
    pressure_fill_cfg(&cfg, c, /*pressure_ops=*/0u);  /* 0 = manual */
    if (tgen_write_cfg_regs(h, 1, &cfg)) {
        pressure_disarm(h, "tgen_pressure_start: config write failed");
        return -1;
    }

    /* PIN the mode; do not OR into it. Every other mode bit is refused by the
     * pressure guard, so TGEN_MODE_PRESSURE alone is the only legal word here
     * and a leftover bit could only get this launch refused. The read-back is
     * purely so a leftover gets SAID: a stale bit 3 in particular means
     * somebody's pressure run was never stopped. */
    if (reg_rd64(h, TGEN_MODE_REG, &modev)) {
        fprintf(stderr, "tgen_pressure_start: failed to read TGEN_MODE_REG: "
                "%s\n", strerror(errno));
        pressure_disarm(h, "tgen_pressure_start: mode read failed");
        return -1;
    }
    if ((uint32_t)(modev & TGEN_MODE_ALL) != 0)
        DEBUG("[tgen_pressure:dbg] TGEN_MODE was 0x%x on entry (sticky, not "
              "set by this call) — pinning it to TGEN_MODE_PRESSURE alone\n",
              (unsigned)(modev & TGEN_MODE_ALL));

    if (tgen_set_mode(h, TGEN_MODE_PRESSURE)) {
        pressure_disarm(h, "tgen_pressure_start: set_mode failed");
        return -1;
    }

    /* Arm BSTAT immediately before the launch. Counting starts at the first
     * task launch AFTER the arm, so an earlier arm would still be correct —
     * pairing them here just keeps the window's two ends visible together. */
    if (tgen_bstat_arm(h)) {
        pressure_disarm(h, "tgen_pressure_start: bstat arm failed");
        return -1;
    }

    DEBUG("[tgen_pressure:dbg] launching manual pressure: base=0x%016llx "
          "n_addrs=%u stride=%u hint=0x%x mops=%.1f max_ms=%u (%u lines "
          "touched, spanning %llu bytes)\n",
          (unsigned long long)c->base, c->n_addrs, c->stride,
          (unsigned)c->hint4, c->mops, c->max_ms, c->n_addrs,
          (unsigned long long)c->n_addrs * (unsigned long long)c->stride);

    /* Stamped immediately before the launch write — after the logging, so the
     * fprintf is not inside the measured duration, and before the write, so a
     * ceiling that must not under-estimate does not. The ceiling is THIS run's
     * declared one, already refused by the validator if it was out of range. */
    h->pressure_t0_ms  = mono_ms();
    h->pressure_max_ms = c->max_ms;

    if (reg_wr64(h, TGEN_DATA_FRAME_VALID, 1ull)) {
        fprintf(stderr, "tgen_pressure_start: failed to write "
                "DATA_FRAME_VALID: %s\n", strerror(errno));
        pressure_disarm(h, "tgen_pressure_start: launch write failed");
        return -1;
    }

    /* DID THE RTL TAKE IT? One register read settles it, and it is worth the
     * round trip.
     *
     * A refusal is decided in CTL_IDLE within a few 400 MHz cycles and pushes a
     * completion straight away, while a RUNNING manual pressure task leaves
     * LAST_TASK_DONE at zero forever. This read is ~1 us — three orders of
     * magnitude longer than the CSR->AXI command crossing — so a refusal is
     * already visible by the time it lands.
     *
     * The refusal this cannot pre-empt host-side is the one a pressure caller
     * is most likely to hit (a unified trace running), and without this check
     * it would surface only much later, as an empty BSTAT window at stop time
     * with nothing to say why. */
    if (reg_rd64(h, TGEN_LAST_TASK_DONE, &done)) {
        fprintf(stderr, "tgen_pressure_start: failed to read LAST_TASK_DONE "
                "after the launch: %s\n", strerror(errno));
        pressure_disarm(h, "tgen_pressure_start: post-launch read failed");
        return -1;
    }
    if ((done & 0x7u) != 0) {
        st = (tgen_status_t)(done & 0x7u);
        /* Completes at once — the status is already non-zero. This is only to
         * ACK the push, so DEVICE_READY returns to 1 and the device is
         * immediately reusable. */
        (void)tgen_wait_batch(h, NULL);

        if (st == TGEN_STATUS_REFUSED)
            fprintf(stderr,
                "tgen_pressure_start: the RTL REFUSED this launch even though "
                "the host-side mirror passed. Nothing was issued — no AR, no "
                "batch — so this is a config error and it is retryable with no "
                "reset and no recovery ladder. The likeliest cause is the one "
                "term tgen_pressure_validate() cannot see: a unified trace is "
                "running (the ring takes one beat per cycle, so pressure would "
                "flood it). Stop the trace, or check TGEN_MODE (0x%04x) and "
                "TGEN_CACHE_HINT (0x%04x) for a value another process wrote.\n",
                (unsigned)TGEN_MODE_REG, (unsigned)TGEN_CACHE_HINT_REG);
        else
            fprintf(stderr, "tgen_pressure_start: the launch completed "
                    "immediately as %s instead of running. Manual pressure has "
                    "no natural end, so any completion here is a failure.\n",
                    tgen_status_str(st));

        pressure_disarm(h, "tgen_pressure_start: launch not accepted");
        return -1;
    }

    h->pressure_active = 1;
    return 0;
}

int tgen_pressure_stop(tgen_handle_t *h, tgen_bstat_t *out)
{
    tgen_batch_result_t br;
    uint64_t            elapsed_ms = 0;
    uint32_t            ceiling_ms = 0;
    int                 had_session;
    int                 rc = 0;

    if (!h) {
        fprintf(stderr, "tgen_pressure_stop: handle must not be NULL\n");
        return -1;
    }

    had_session = h->pressure_active;
    if (had_session) {
        elapsed_ms = mono_ms() - h->pressure_t0_ms;
        ceiling_ms = h->pressure_max_ms;   /* THIS run's declared ceiling, read
                                            * before the disarm clears it */
    } else
        DEBUG("[tgen_pressure:dbg] stop with no session open on this handle — "
              "running as the recovery path; the stop and the disarm are both "
              "idempotent\n");

    /* 1. THE SHUTTER FIRES BEFORE THE STOP. A stop drains the requests already
     *    in flight, and those cycles are not pressure: folding them into the
     *    window would dilute every rate derived from it. A shutter is a sample,
     *    not a halt, so the engine keeps issuing underneath this call. */
    if (out && tgen_bstat_snapshot(h, out, /*timeout_ms=*/10u)) {
        fprintf(stderr, "tgen_pressure_stop: the BSTAT snapshot failed — the "
                "run is still stopped below, but this window has no counters "
                "and is not a measurement\n");
        rc = -1;
    }

    /* 2. Stop issuing and drain. */
    if (tgen_cmd(h, TGEN_CMD_STOP_BOTH))
        rc = -1;

    /* 3. Disarm HERE, between the stop command and its completion, not after.
     *    Doing it now shrinks the window in which a crash, or the wait timeout
     *    below, would leave TGEN_MODE bit 3 set — from seconds to
     *    microseconds. Two independent reasons it cannot disturb the drain:
     *    the running engine works off its OWN latched copy of the mode word
     *    (the CSR register is only re-read at the next cfg_load), and a
     *    STOP_BOTH command packet ignores the config payload entirely. */
    if (pressure_disarm(h, "tgen_pressure_stop"))
        rc = -1;

    /* 4. Collect the completion.
     *
     *    tgen_wait_batch() RETURNS -1 ON A GRACEFUL STOP, BY DESIGN: its
     *    question is "did the batch run to completion", and the answer for a
     *    stop is no. For manual pressure the answer we want is the opposite —
     *    TGEN_STATUS_STOPPED is the intended terminus and the only healthy one.
     *    So read the aggregate, never the return code. This is the single
     *    easiest thing to get wrong in this file.
     *
     *    br is zeroed first because tgen_wait_batch() only fills it once its
     *    poll has succeeded; on a timeout it returns without touching it, and
     *    TGEN_STATUS_INVALID (0) is exactly the right reading for that. */
    memset(&br, 0, sizeof(br));
    (void)tgen_wait_batch(h, &br);

    if (br.agg != TGEN_STATUS_STOPPED && br.agg != TGEN_STATUS_SUCCESS) {
        if (br.agg == TGEN_STATUS_INVALID)
            fprintf(stderr, "tgen_pressure_stop: no completion arrived for the "
                    "STOP within the wait timeout. The engine may still be "
                    "draining. Escalate with `sudo bin/tgen_test %s "
                    "--reset-only`.\n", h->bdf[0] ? h->bdf : "<BDF>");
        else
            fprintf(stderr, "tgen_pressure_stop: the run ended as %s, not a "
                    "graceful stop\n", tgen_status_str(br.agg));
        rc = -1;
    }

    /* 5. THIS RUN'S OWN ceiling, checked last so a real hardware failure is
     *    reported ahead of it — but just as fatal to the row. The value came
     *    from tgen_pressure_cfg_t.max_ms and was already refused up front if it
     *    was above TGEN_PRESSURE_MAX_MS, so what is left here is the caller
     *    overrunning a window it chose. Past that window the engine's 32-bit
     *    req_counter / resp_counter can have wrapped, and a wrapped counter
     *    reads exactly like a small one. (The task cycle counter saturates and
     *    raises cycles_ovfl, so that one at least announces itself; the two op
     *    counters do not.) */
    if (had_session && elapsed_ms > (uint64_t)ceiling_ms) {
        fprintf(stderr, "tgen_pressure_stop: the run lasted %llu ms, past the "
                "%u ms ceiling THIS RUN DECLARED (tgen_pressure_cfg_t.max_ms). "
                "The engine's 32-bit op counters wrap at ~10.7 s at 400 Mops/s "
                "and give no sign of having done so, so this run is out of "
                "contract and the row is not publishable. The BSTAT counters "
                "above are 64-bit and are themselves still sound — but the "
                "window they cover is over the limit. Shorten the run, or "
                "declare a larger max_ms (up to %u ms).\n",
                (unsigned long long)elapsed_ms, ceiling_ms,
                TGEN_PRESSURE_MAX_MS);
        rc = -1;
    }

    if (had_session)
        DEBUG("[tgen_pressure:dbg] stopped after %llu ms, status %s%s\n",
              (unsigned long long)elapsed_ms, tgen_status_str(br.agg),
              out ? "" : " (no snapshot requested)");
    return rc;
}

/* The rate a finite budget is ADMITTED against — never a published figure, and
 * never a promise. See the TGEN_PRESSURE_RATE_* block in the header for the
 * provenance of the two constants and for why the engine's structural 400
 * Mops/s is the wrong number here.
 *
 * A caller-supplied cap below the hint's own rate binds instead: an offered
 * load of 10 Mops/s really does take 100x longer than an unpaced one, and a
 * budget sized as if it did not would be admitted and then time out. */
static double pressure_admit_mops(const tgen_pressure_cfg_t *c)
{
    double r = (c->hint4 == TGEN_HINT_RD_NC) ? TGEN_PRESSURE_RATE_NC_MOPS
                                             : TGEN_PRESSURE_RATE_ALLOC_MOPS;
    if (c->mops > 0.0 && c->mops < r)
        r = c->mops;
    return r;
}

int tgen_active_bw_run(tgen_handle_t *h, const tgen_pressure_cfg_t *c,
                       uint32_t total_ops, tgen_batch_result_t *out,
                       tgen_bstat_t *bstat)
{
    char                why[224];
    tgen_config_t       cfg;
    tgen_batch_result_t br;
    double              admit_mops, need_ms;
    uint32_t            wait_ms;
    int                 wait_rc;
    int                 rc = 0;

    if (!h || !c) {
        fprintf(stderr, "tgen_active_bw_run: handle and config must not be "
                "NULL\n");
        return -1;
    }
    if (out)   memset(out,   0, sizeof(*out));
    if (bstat) memset(bstat, 0, sizeof(*bstat));
    memset(&br, 0, sizeof(br));

    /* PRESSURE_OPS = 0 is MANUAL pressure: a run with no end. Launching it
     * from a call that then waits for a completion would burn the wait timeout
     * and return with the device still issuing — the exact accidental leak
     * this API is shaped to prevent. Refuse it by name; the manual shape has
     * its own entry point. */
    if (total_ops == 0) {
        fprintf(stderr, "tgen_active_bw_run: total_ops must be >= 1. A budget "
                "of 0 means MANUAL pressure, which never completes on its own "
                "— use tgen_pressure_start()/tgen_pressure_stop() for that "
                "shape.\n");
        return -1;
    }
    if (total_ops > TGEN_PRESSURE_MAX_OPS) {
        fprintf(stderr, "tgen_active_bw_run: total_ops %u exceeds "
                "TGEN_PRESSURE_MAX_OPS (%u). Even on the fastest hint that "
                "budget cannot finish inside the %u ms maximum contract, and "
                "the 32-bit task counters wrap at ~10.7 s.\n",
                total_ops, TGEN_PRESSURE_MAX_OPS, TGEN_PRESSURE_MAX_MS);
        return -1;
    }

    /* The guard table, including this run's declared max_ms. Runs before the
     * budget-vs-rate check below because that check divides by a rate the
     * validator is what proves sane. */
    if (tgen_pressure_validate(c, TGEN_MODE_PRESSURE, why, sizeof(why))) {
        fprintf(stderr, "tgen_active_bw_run: refused host-side, nothing was "
                "written: %s\n", why);
        return -1;
    }

    /* CAN THIS BUDGET ACTUALLY FINISH INSIDE THE RUN'S OWN WINDOW?
     *
     * Refusing here is the whole point: the alternative is to launch, wait out
     * the completion deadline, and then report a perfectly healthy engine as a
     * suspected wedge — pointing the operator at the reset ladder, which on
     * this rig is itself a risk. The estimate is deliberately conservative and
     * the message quotes it, so a wrong assumption is visible. */
    admit_mops = pressure_admit_mops(c);
    need_ms    = (double)total_ops / (admit_mops * 1000.0);
    if (need_ms > (double)c->max_ms) {
        fprintf(stderr, "tgen_active_bw_run: REFUSED a %u-op budget: at the "
                "%.0f Mops/s this hint achieves it needs ~%.0f ms, past the "
                "%u ms ceiling this run declared (tgen_pressure_cfg_t.max_ms, "
                "itself capped at %u ms by the 32-bit counter wrap). Nothing "
                "was written. Either shorten the budget to <= %.0f ops, or "
                "raise max_ms. NOTE the assumed rate is this project's own "
                "measurement, not a spec figure: %.0f Mops/s for RD_NC, "
                "%.0f for the allocating hints, whichever a caller-supplied "
                "mops cap lowers it to.\n",
                total_ops, admit_mops, need_ms, c->max_ms,
                TGEN_PRESSURE_MAX_MS,
                admit_mops * 1000.0 * (double)c->max_ms,
                TGEN_PRESSURE_RATE_NC_MOPS, TGEN_PRESSURE_RATE_ALLOC_MOPS);
        return -1;
    }

    /* A manual run owns the device until it is stopped; launching over it
     * would silently replace it. */
    if (h->pressure_active) {
        fprintf(stderr, "tgen_active_bw_run: a manual pressure run is open on "
                "this handle. Call tgen_pressure_stop() first.\n");
        return -1;
    }

    if (tgen_reset(h))       return -1;
    if (tgen_check_ready(h)) return -1;

    /* ==================== ARM POINT ====================================
     * Every return below this line goes through pressure_disarm(). It starts at
     * the config-bank write for the same reason as in tgen_pressure_start():
     * that write programs the sticky TGEN_RATE and, here, a nonzero
     * TGEN_PRESSURE_OPS.
     *
     * The owner-death guard is installed here too. This shape does not outlive
     * its call, but it BLOCKS inside one for up to max_ms + the drain margin,
     * and a SIGINT arriving during that wait kills the process just as dead —
     * with MODE[3] set, a budget programmed and the engine mid-batch. Same
     * hole, shorter window. */
    pressure_guard_arm(h);

    /* One write of the whole config bank — TGEN_RATE and TGEN_PRESSURE_OPS
     * included, and PRESSURE_OPS is nonzero for this shape. */
    pressure_fill_cfg(&cfg, c, total_ops);
    if (tgen_write_cfg_regs(h, 1, &cfg)) {
        pressure_disarm(h, "tgen_active_bw_run: config write failed");
        return -1;
    }

    /* Same pinning argument as tgen_pressure_start(). */
    if (tgen_set_mode(h, TGEN_MODE_PRESSURE)) {
        pressure_disarm(h, "tgen_active_bw_run: set_mode failed");
        return -1;
    }

    /* ARM BSTAT HERE, AND IT CANNOT BE DONE BY THE CALLER.
     *
     * This function soft-resets above, and traffic_generator_axi.sv:494 folds
     * `ctl_state == CTL_IDLE && cmd_is_reset` into bstat_disarm_strobe, which
     * zeroes the 45 counters and clears `armed`. tgen_check_ready() guarantees
     * the controller IS idle there, so the fold always applies. A caller who
     * armed immediately before this call would therefore get an all-zero
     * snapshot, and tgen_bstat_check_identities() would report "bat_cycles=0"
     * naming two causes that are not the real one. There is no window between
     * the internal reset and this point that a caller can reach — hence the arm
     * lives here and the snapshot is an out-parameter.
     *
     * Armed unconditionally, even for @bstat == NULL: the reset already wiped
     * the counters, so leaving them disarmed would only mean the next user of
     * the file inherits a stopped window with nothing to say why. */
    if (tgen_bstat_arm(h)) {
        pressure_disarm(h, "tgen_active_bw_run: bstat arm failed");
        return -1;
    }

    DEBUG("[tgen_pressure:dbg] launching finite pressure: base=0x%016llx "
          "n_addrs=%u stride=%u hint=0x%x mops=%.1f total_ops=%u "
          "(predicted %.0f ms at %.0f Mops/s, ceiling %u ms)\n",
          (unsigned long long)c->base, c->n_addrs, c->stride,
          (unsigned)c->hint4, c->mops, total_ops, need_ms, admit_mops,
          c->max_ms);

    if (reg_wr64(h, TGEN_DATA_FRAME_VALID, 1ull)) {
        fprintf(stderr, "tgen_active_bw_run: failed to write "
                "DATA_FRAME_VALID: %s\n", strerror(errno));
        pressure_disarm(h, "tgen_active_bw_run: launch write failed");
        return -1;
    }

    /* The finite shape ends itself, so the ordinary batch wait is the right
     * instrument — but NOT with its default deadline. That default is sized for
     * a task nobody budgeted; this one has a declared window, so the deadline
     * is that window plus the drain margin. Using the default here is what made
     * an ordinary allocating budget read as a wedge. No post-launch refusal
     * probe is needed: a refusal IS a completion, so the wait picks it up as
     * TGEN_STATUS_REFUSED instead of hanging. */
    wait_ms = c->max_ms + TGEN_PRESSURE_DRAIN_MS;
    wait_rc = tgen_wait_batch_timeout(h, &br, wait_ms);
    if (wait_rc && br.agg == TGEN_STATUS_INVALID) {
        /* Nothing completed: the budget is still being spent, or the device is
         * wedged. Either way the engine must not be left issuing with bit 3
         * set, so stop it before disarming. Best effort — if the device is
         * wedged, the second wait fails too and the message below is the
         * caller's next step. */
        fprintf(stderr, "tgen_active_bw_run: no completion within %u ms for a "
                "%u-op budget predicted at ~%.0f ms. The budget was admitted "
                "against %.0f Mops/s, so either this corner runs slower than "
                "that (which is a FINDING — re-run with a smaller budget and "
                "read the achieved rate off BSTAT) or the IP is wedged — "
                "escalate with `sudo bin/tgen_test %s --reset-only`. Stopping "
                "the engine now.\n",
                wait_ms, total_ops, need_ms, admit_mops,
                h->bdf[0] ? h->bdf : "<BDF>");
        (void)tgen_cmd(h, TGEN_CMD_STOP_BOTH);
        (void)tgen_wait_batch(h, NULL);
    }

    /* SHUTTER BEFORE THE DISARM, and as early after the completion as the code
     * allows. BSTAT's `counting` is cleared only by an arm or a disarm, so
     * BAT_CYCLES keeps advancing from the batch's end until this shutter lands
     * — one MMIO round trip. On a short budget that tail is not negligible;
     * the header says to read the rate off BAT_BUSY_CYCLES there. */
    if (bstat && tgen_bstat_snapshot(h, bstat, /*timeout_ms=*/10u)) {
        fprintf(stderr, "tgen_active_bw_run: the BSTAT snapshot failed — the "
                "batch result below is still valid, but this row has no "
                "in-fabric witness\n");
        rc = -1;
    }

    if (pressure_disarm(h, "tgen_active_bw_run"))
        rc = -1;

    if (out) *out = br;

    switch (br.agg) {
    case TGEN_STATUS_SUCCESS:
        /* A SUCCESS aggregate with a failing return code means the register
         * readback or the TASK_DONE_ACK write failed — the batch ran, but the
         * record may be short and the FSM may not have been released. */
        if (wait_rc) {
            fprintf(stderr, "tgen_active_bw_run: the batch reported SUCCESS but "
                    "a register access in the readback/ACK failed; the "
                    "completion may not be acknowledged\n");
            rc = -1;
        }
        break;
    case TGEN_STATUS_REFUSED:
        fprintf(stderr,
            "tgen_active_bw_run: the RTL REFUSED this launch even though the "
            "host-side mirror passed. Nothing was issued, so it is a config "
            "error and is retryable with no reset. The likeliest cause is the "
            "one term tgen_pressure_validate() cannot see: a unified trace is "
            "running.\n");
        rc = -1;
        break;
    case TGEN_STATUS_INVALID:
        rc = -1;   /* already reported above */
        break;
    default:
        fprintf(stderr, "tgen_active_bw_run: batch ended as %s\n",
                tgen_status_str(br.agg));
        rc = -1;
        break;
    }

    /* A saturated cycle counter voids every rate the row could carry, by an
     * unknown factor, so the row is not publishable even though the batch
     * itself succeeded. @out still carries the flag and the raw counters so
     * the caller can see what happened. */
    if (br.p1.cycles_ovfl) {
        fprintf(stderr, "tgen_active_bw_run: cycles_ovfl is set — the 32-bit "
                "cycle counter saturated at 0xFFFFFFFF (>%.1f s at %.1f MHz), "
                "so cycles=%u is a floor, not a measurement. This row is not "
                "publishable.\n",
                (double)0xFFFFFFFFu / (double)TGEN_TIMER_HZ,
                (double)TGEN_TIMER_HZ / 1e6, br.p1.cycles);
        rc = -1;
    }

    if (rc == 0)
        DEBUG("[tgen_pressure:dbg] finite pressure done: req=%u resp=%u "
              "cycles=%u (%.1f Mops/s offered budget %u)\n",
              br.p1.req_counter, br.p1.resp_counter, br.p1.cycles,
              br.p1.cycles ? (double)br.p1.resp_counter
                             * (TGEN_PLD_CLK_HZ / 1e6) / (double)br.p1.cycles
                           : 0.0,
              total_ops);
    return rc;
}

/* ---- status helpers ----------------------------------------------------- */

const char *tgen_status_str(tgen_status_t st)
{
    switch (st) {
    case TGEN_STATUS_INVALID: return "invalid (running, no task, or port not armed)";
    case TGEN_STATUS_SUCCESS: return "success";
    case TGEN_STATUS_STOPPED: return "stopped (graceful STOP_BOTH, drained)";
    case TGEN_STATUS_REFUSED: return "refused (see fpga_spec 4.11)";
    case TGEN_STATUS_SLVERR:  return "error: SLVERR";
    case TGEN_STATUS_DECERR:  return "error: DECERR";
    default:                  return "error: unknown";
    }
}
