/**
 * File: include/tools/cxl_dvsec_dump.h
 * Description: CXL-specific DVSEC definitions (Test Capability).
 */

#ifndef __CXL_DVSEC_DUMP_H__
#define __CXL_DVSEC_DUMP_H__

#include <stdint.h>

// CXL Specific Constants
#define CXL_VENDOR_ID           0x1e98  // Intel/IP specific vendor ID for your CXL device
#define CXL_DVSEC_ID_TEST_CAP   0x0Au   // CXL Test Capability ID

// Offsets inside the CXL Test Capability (relative to cap start)
#define CXL_TEST_LOCK_OFFSET              0x0Au
#define CXL_TEST_CAP1_OFFSET              0x0Cu
#define CXL_TEST_CAP2_OFFSET              0x10u
#define CXL_TEST_CFG_BASE_LO_OFFSET       0x14u
#define CXL_TEST_CFG_BASE_HI_OFFSET       0x18u

// Bitmasks for Test Capability 1
#define CXL_CAP1_SELF_CHECKING            (1u << 0)
#define CXL_CAP1_ALGO_1A                  (1u << 1)
#define CXL_CAP1_ALGO_1B                  (1u << 2)
#define CXL_CAP1_ALGO_2                   (1u << 3)
// ... (add other capability bits as needed)
#define CXL_CAP1_CFG_SIZE_MASK            0xFF000000u
#define CXL_CAP1_CFG_SIZE_SHIFT           24

// Bitmasks for Test Capability 2
#define CXL_CAP2_CACHE_SIZE_MASK          0x00003FFFu
#define CXL_CAP2_CACHE_SIZE_SHIFT         0
#define CXL_CAP2_SIZE_UNITS_MASK          0x0000C000u
#define CXL_CAP2_SIZE_UNITS_SHIFT         14
#define CXL_CAP2_UNITS_BYTES              0u
#define CXL_CAP2_UNITS_KB                 1u
#define CXL_CAP2_UNITS_MB                 2u

// Config Base Low
#define CXL_CFG_LO_BASELOW_MASK           0xFFFFFFF0u
#define CXL_CFG_LO_BASELOW_SHIFT          4

/**
 * dump_cxl_dvsec
 * Prints the CXL Test Capability details found at the given offset.
 */
void dump_cxl_dvsec(const uint8_t *buf, uint32_t offset);

#endif // __CXL_DVSEC_DUMP_H__