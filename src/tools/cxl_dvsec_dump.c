/**
 * File: src/tools/cxl_dvsec_dump.c
 * Description: Logic to dump CXL Test Capability details.
 */

#include "tools/cxl_dvsec_dump.h"
#include "tools/dvsec.h" // For rd16, rd32 helpers
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_cap1(uint32_t cap1) {
    // Note: You can expand this list with all the bits from your original file
    struct { uint32_t m; const char *n; } bits[] = {
        {DVSEC_CAP1_SELF_CHECKING,      "SelfChecking"},
        {DVSEC_CAP1_ALGO_1A,            "Alg1a"},
        {DVSEC_CAP1_ALGO_1B,            "Alg1b"},
        {DVSEC_CAP1_ALGO_2,             "Alg2"},
        {DVSEC_CAP1_RDCURR,             "RdCurr"},
        {DVSEC_CAP1_RDOWN,              "RdOwn"},
        {DVSEC_CAP1_RDSHARED,           "RdShared"},
        {DVSEC_CAP1_RDANY,              "RdAny"},
        {DVSEC_CAP1_RDOWN_NODATA,       "RdOwnNoData"},
        {DVSEC_CAP1_ITOMWR,             "ItoMWr"},
        {DVSEC_CAP1_MEMWR,              "MemWr"},
        {DVSEC_CAP1_CLFLUSH,            "CLFlush"},
        {DVSEC_CAP1_CLEAN_EVICT,        "CleanEvict"},
        {DVSEC_CAP1_DIRTY_EVICT,        "DirtyEvict"},
        {DVSEC_CAP1_CLEAN_EVICT_NODATA, "CleanEvictNoData"},
        {DVSEC_CAP1_WOWRINV,            "WOWrInv"},
        {DVSEC_CAP1_WOWRINVF,           "WOWrInvF"},
        {DVSEC_CAP1_WRINV,              "WrInv"},
        {DVSEC_CAP1_CACHE_FLUSHED,      "CacheFlushed"},
        {DVSEC_CAP1_UNEXP_COMPLETION,   "UnexpectedCompletion"},
        {DVSEC_CAP1_COMPLETION_TIMEOUT_INJECTION, "CompletionTimeoutInj"},
    };

    printf("  Cap1 bits : 0x%08x\n", cap1);
    printf("   Support  :");
    for (size_t i = 0; i < sizeof(bits)/sizeof(bits[0]); i++) {
        if (cap1 & bits[i].m) printf(" %s", bits[i].n);
    }
    printf("\n");

    uint32_t sz = (cap1 & CXL_CAP1_CFG_SIZE_MASK) >> CXL_CAP1_CFG_SIZE_SHIFT;
    printf("   CfgSizeB : %08x bytes (DVSEC payload size)\n", sz);
}

static void print_cap2(uint32_t cap2) {
    uint32_t sz = (cap2 & CXL_CAP2_CACHE_SIZE_MASK) >> CXL_CAP2_CACHE_SIZE_SHIFT;
    uint32_t u  = (cap2 & CXL_CAP2_SIZE_UNITS_MASK) >> CXL_CAP2_SIZE_UNITS_SHIFT;
    const char *us = (u == CXL_CAP2_UNITS_BYTES) ? "B" :
                     (u == CXL_CAP2_UNITS_KB)    ? "KB" : "MB";
    printf("  Cap2      : 0x%08x  (CacheSize=%u %s)\n", cap2, sz, us);
}

static uint64_t decode_cafu_base(uint32_t base_lo, uint32_t base_hi) {
    uint64_t lo = (uint64_t)((base_lo & CXL_CFG_LO_BASELOW_MASK) >> CXL_CFG_LO_BASELOW_SHIFT);
    return ((uint64_t)base_hi << 32) | (lo << 4);
}

void dump_cxl_dvsec(const uint8_t *buf, uint32_t base) {
    printf("Found CXL Type 2 Device DVSEC at offset 0x%x\n", base);

    uint16_t lock = buf_rd16(buf + base, CXL_TEST_LOCK_OFFSET);
    uint32_t cap1 = buf_rd32(buf + base, CXL_TEST_CAP1_OFFSET);
    uint16_t cap2 = buf_rd16(buf + base, CXL_TEST_CAP2_OFFSET);
    uint32_t blo  = buf_rd32(buf + base, CXL_TEST_CFG_BASE_LO_OFFSET);
    uint32_t bhi  = buf_rd32(buf + base, CXL_TEST_CFG_BASE_HI_OFFSET);

    printf("DVSEC @ 0x%03x:\n", base);
    printf("  TestLock  : 0x%01x (write 1 to lock)\n", lock);
    print_cap1(cap1);
    print_cap2(cap2);
    printf("  BaseLow   : 0x%08x\n", blo);
    printf("  BaseHigh  : 0x%08x\n", bhi);

    uint64_t cafu_base = decode_cafu_base(blo, bhi);
    printf("  CAFU MMIO : 0x%016lx (PF0 BAR0 + offset)\n", cafu_base);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <domain:bus:dev.func>\n", argv[0]);
        return 1;
    }

    char path[256];
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", argv[1]);

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("Error opening PCI config");
        return 1;
    }

    // Allocate buffer for Extended PCI Config Space (4KB)
    uint8_t buf[4096];
    ssize_t n = pread(fd, buf, sizeof(buf), 0);
    close(fd);

    if (n < PCIE_CAP_START) {
        fprintf(stderr, "Short read (%zd bytes). No extended config space available.\n", n);
        return 1;
    }

    printf("Scanning PCIe extended caps for %s ...\n", argv[1]);

    // 1. Find the offset using the generic helper
    uint32_t offset = find_dvsec_offset(buf, (size_t)n, CXL_VENDOR_ID, CXL_DVSEC_ID_TEST_CAP);

    if (offset != 0) {
        // 2. Dump the specific details using the CXL helper
        dump_cxl_dvsec(buf, offset);
    } else {
        printf("Did not find CXL Test Capability DVSEC (VendorID=0x%04x, DvsecID=0x%04x)\n", 
               CXL_VENDOR_ID, CXL_DVSEC_ID_TEST_CAP);
        return 1;
    }

    return 0;
}