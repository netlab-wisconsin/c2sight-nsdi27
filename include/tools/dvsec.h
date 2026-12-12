/**
 * File: include/tools/dvsec.h
 * Description: Common definitions for PCI DVSEC discovery.
 */

#ifndef __DVSEC_H__
#define __DVSEC_H__

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>


// Standard PCI/DVSEC constants
#define PCIE_CAP_START    0x100
#define PCIE_CAP_SIZE     0x1000
#define PCIE_CAP_HDR_SZ   0x10
#define ID_DVSEC          0x0023

// Offsets within a DVSEC Capability Structure
#define DVSEC_HEADER1_OFFSET    0x04
#define DVSEC_HEADER2_OFFSET    0x08

// Vendor Specific Header 1 Fields
#define DVSEC_VENDOR_ID_OFFSET  0
#define DVSEC_VENDOR_ID_MASK    0xffff
#define DVSEC_REVISION_OFFSET   16
#define DVSEC_REVISION_MASK     0xf
#define DVSEC_LENGTH_OFFSET     20
#define DVSEC_LENGTH_MASK       0xfff

// Vendor Specific Header 2 Fields
#define DVSEC_ID_OFFSET         0
#define DVSEC_ID_MASK           0xffff

/* ---- Test Lock (offset 0x0A) ---------------------------------------------- */

#define DVSEC_TEST_LOCK_BIT           (1u << 0)  /* write 1b1 to lock */

/* ---- Test Capability 1 (offset 0x0C) -------------------------------------- */
/* Read-only feature bitmap + size.                                           */

#define DVSEC_CAP1_SELF_CHECKING      (1u << 0)
#define DVSEC_CAP1_ALGO_1A            (1u << 1)
#define DVSEC_CAP1_ALGO_1B            (1u << 2)
#define DVSEC_CAP1_ALGO_2             (1u << 3)

#define DVSEC_CAP1_RDCURR             (1u << 4)
#define DVSEC_CAP1_RDOWN              (1u << 5)
#define DVSEC_CAP1_RDSHARED           (1u << 6)
#define DVSEC_CAP1_RDANY              (1u << 7)
#define DVSEC_CAP1_RDOWN_NODATA       (1u << 8)
#define DVSEC_CAP1_ITOMWR             (1u << 9)
#define DVSEC_CAP1_MEMWR              (1u << 10)
#define DVSEC_CAP1_CLFLUSH            (1u << 11)
#define DVSEC_CAP1_CLEAN_EVICT        (1u << 12)
#define DVSEC_CAP1_DIRTY_EVICT        (1u << 13)
#define DVSEC_CAP1_CLEAN_EVICT_NODATA (1u << 14)
#define DVSEC_CAP1_WOWRINV            (1u << 15)
#define DVSEC_CAP1_WOWRINVF           (1u << 16)
#define DVSEC_CAP1_WRINV              (1u << 17)
#define DVSEC_CAP1_CACHE_FLUSHED      (1u << 18)
#define DVSEC_CAP1_UNEXP_COMPLETION   (1u << 19)
#define DVSEC_CAP1_COMPLETION_TIMEOUT_INJECTION (1u << 20)
/* 23:20 reserved */
#define DVSEC_CAP1_CFG_SIZE_MASK      0xFF000000u  /* 31:24 bytes */
#define DVSEC_CAP1_CFG_SIZE_SHIFT     24

/* ---- Test Capability 2 (offset 0x10) -------------------------------------- */

#define DVSEC_CAP2_CACHE_SIZE_MASK    0x00003FFFu  /* 13:0 */
#define DVSEC_CAP2_CACHE_SIZE_SHIFT   0
#define DVSEC_CAP2_SIZE_UNITS_MASK    0x0000C000u  /* 15:14 */
#define DVSEC_CAP2_SIZE_UNITS_SHIFT   14
#define DVSEC_CAP2_UNITS_BYTES        0u           /* 00b */
#define DVSEC_CAP2_UNITS_KB           1u           /* 01b */
#define DVSEC_CAP2_UNITS_MB           2u           /* 10b */

/* ---- Test Configuration Base Low (offset 0x14) ---------------------------- */
/* Points to MMIO window holding the Test Configuration registers (CAFU CSR). */

#define DVSEC_CFG_LO_MEMSPACE_IND     (1u << 0)    /* must be 0b0 */

#define DVSEC_CFG_LO_TYPE_MASK        0x00000006u  /* 2:1 */
#define DVSEC_CFG_LO_TYPE_SHIFT       1
#define DVSEC_CFG_LO_TYPE_32BIT       0u           /* 00b */
// 01b reserved
#define DVSEC_CFG_LO_TYPE_64BIT       2u           /* 10b */
// 11b reserved

#define DVSEC_CFG_LO_RSVD_BIT3        (1u << 3)    /* must be 1b0 by dev */

#define DVSEC_CFG_LO_BASELOW_MASK     0xFFFFFFF0u  /* 31:4 */
#define DVSEC_CFG_LO_BASELOW_SHIFT    4

/* ---- Test Configuration Base High (offset 0x18) --------------------------- */

#define DVSEC_CFG_HI_BASEHIGH_MASK    0xFFFFFFFFu
#define DVSEC_CFG_HI_BASEHIGH_SHIFT   0

// Helper macros for reading from a config-space buffer (distinct from the
// volatile MMIO helpers of the same short name in common.h).
static inline uint16_t buf_rd16(const uint8_t *buf, uint32_t off) {
    return *(const uint16_t *)(buf + off);
}

static inline uint32_t buf_rd32(const uint8_t *buf, uint32_t off) {
    return *(const uint32_t *)(buf + off);
}

/**
 * find_dvsec_offset
 * Scans the PCIe extended config space buffer for a specific DVSEC capability.
 * * @param buf       Pointer to the config space buffer (must contain extended space)
 * @param buf_size  Size of the buffer (should be at least 4096 bytes)
 * @param vendor_id The Vendor ID to match (e.g., 0x8086 for Intel)
 * @param dvsec_id  The DVSEC ID to match (e.g., 0x1 for PMON, 0xA for CXL Test)
 * * @return The offset of the matching DVSEC capability, or 0 if not found.
 */
uint32_t find_dvsec_offset(const uint8_t *buf, size_t buf_size, uint16_t vendor_id, uint16_t dvsec_id);

#endif // __DVSEC_H__