/**
 * File: src/tools/dvsec.c
 * Description: Implementation of common DVSEC discovery logic.
 */

#include "tools/dvsec.h"
#include <stdio.h>

uint32_t find_dvsec_offset(const uint8_t *buf, size_t buf_size, uint16_t vendor_id, uint16_t dvsec_id) {
    // Linear sweep to catch capabilities even if the linked list is broken or complex to parse
    // Starting at 0x100 where PCIe Extended Caps begin
    for (uint32_t p = PCIE_CAP_START; p + PCIE_CAP_HDR_SZ <= (uint32_t)buf_size; p += 4) {
        uint16_t cap_id = buf_rd16(buf, p);

        // Check if this is a DVSEC Capability
        if (cap_id == ID_DVSEC) {
            // Read Header 1 to check Vendor ID
            uint32_t hdr1 = buf_rd32(buf, p + DVSEC_HEADER1_OFFSET);
            uint16_t vid = (hdr1 >> DVSEC_VENDOR_ID_OFFSET) & DVSEC_VENDOR_ID_MASK;

            // Read Header 2 to check DVSEC ID
            uint32_t hdr2 = buf_rd32(buf, p + DVSEC_HEADER2_OFFSET);
            uint16_t did = (hdr2 >> DVSEC_ID_OFFSET) & DVSEC_ID_MASK;

            if (vid == vendor_id && did == dvsec_id) {
                return p;
            }
        }
    }
    return 0; // Not found
}