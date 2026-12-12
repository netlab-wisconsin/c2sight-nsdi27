/**
 * File: src/tools/pmon_dvsec.c
 * Description: Implementation of Intel Uncore PMON Discovery logic.
 */

#include "tools/pmon_dvsec.h"
#include "tools/dvsec.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <inttypes.h>
#include <dirent.h>
#include <string.h>

// --- Bitmasks (Internal) ---
#define GBL_ACCESS_TYPE_MASK    0xE000000000000000
#define GBL_ACCESS_TYPE_SHIFT   61
#define GBL_MAX_BLOCKS_MASK     0x0000000003FF0000
#define GBL_MAX_BLOCKS_SHIFT    16
#define GBL_STRIDE_MASK         0x000000000000FF00
#define GBL_STRIDE_SHIFT        8
#define GBL_TYPE_MASK           0x00000000000000FF
#define GBL_TYPE_SHIFT          0

#define UNIT_NUM_REGS_MASK      0x00000000000000FF
#define UNIT_NUM_REGS_SHIFT     0
#define UNIT_CTL_OFFSET_MASK    0x000000000000FF00
#define UNIT_CTL_OFFSET_SHIFT   8
#define UNIT_CTR_WIDTH_MASK     0x0000000000FF0000
#define UNIT_CTR_WIDTH_SHIFT    16
#define UNIT_CTR_OFFSET_MASK    0x00000000FF000000
#define UNIT_CTR_OFFSET_SHIFT   24
#define UNIT_STATUS_OFFSET_MASK 0x000000FF00000000
#define UNIT_STATUS_OFFSET_SHIFT 32
#define UNIT_ACCESS_TYPE_MASK   0xE000000000000000
#define UNIT_ACCESS_TYPE_SHIFT  61

#define UNIT_TYPE_MASK          0x000000000000FFFF
#define UNIT_TYPE_SHIFT         0
#define UNIT_ID_MASK            0x00000000FFFF0000
#define UNIT_ID_SHIFT           16
#define UNIT_GBL_STAT_MASK      0x0000FFFF00000000
#define UNIT_GBL_STAT_SHIFT     32

#define GET_FIELD(val, mask, shift) (((val) & (mask)) >> (shift))

// --- Internal Helper ---
static void* map_pmon_table_from_bdf(const char *bdf, int *mem_fd_out, uint64_t *phys_addr_out) {
    char path[256];
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", bdf);

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("Error opening PCI config");
        return NULL;
    }

    uint8_t buf[4096];
    ssize_t n = pread(fd, buf, sizeof(buf), 0);
    close(fd);

    if (n < PCIE_CAP_START) return NULL;

    uint32_t offset = find_dvsec_offset(buf, (size_t)n, INTEL_VENDOR_ID, 
                UNCORE_DISCOVERY_DVSEC_ID_PMON);
    if (offset == 0) return NULL;

    uint32_t bir_reg = buf_rd32(buf, offset + UNCORE_DISCOVERY_BIR_OFFSET);
    uint8_t bir = bir_reg & UNCORE_DISCOVERY_BIR_MASK;
    uint32_t bar_offset = bir_reg & UNCORE_DISCOVERY_BAR_OFFSET_MASK;

    uint32_t bar_reg_offset = 0x10 + (bir * 4);
    uint32_t bar_val_lo = buf_rd32(buf, bar_reg_offset);
    uint64_t phys_addr_base = bar_val_lo & 0xFFFFFFF0;

    if ((bar_val_lo & 0x4) == 0x4) {
        uint32_t bar_val_hi = buf_rd32(buf, bar_reg_offset + 4);
        phys_addr_base |= ((uint64_t)bar_val_hi << 32);
    }

    uint64_t discovery_table_addr = phys_addr_base + bar_offset;
    if (phys_addr_out) *phys_addr_out = discovery_table_addr;

    int mfd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mfd < 0) {
        perror("Error opening /dev/mem");
        return NULL;
    }
    *mem_fd_out = mfd;

    size_t map_size = UNCORE_DISCOVERY_MAP_SIZE; 
    uint64_t page_mask = sysconf(_SC_PAGESIZE) - 1;
    uint64_t map_base = discovery_table_addr & ~page_mask;
    uint64_t map_offset = discovery_table_addr & page_mask;

    void *mapped_base = mmap(NULL, map_size + map_offset, PROT_READ, MAP_SHARED, mfd, map_base);
    if (mapped_base == MAP_FAILED) {
        perror("mmap failed");
        close(mfd);
        return NULL;
    }

    return (uint8_t *)mapped_base + map_offset;
}

int find_pmon_discovery_bdf(void) {
    DIR *d = opendir("/sys/bus/pci/devices");
    if (!d) return 0;

    struct dirent *dir;
    int found_count = 0;
    uint8_t buf[4096];

    printf("Scanning for devices with Vendor=0x%04x, DVSEC ID=0x%x...\n", 
           INTEL_VENDOR_ID, UNCORE_DISCOVERY_DVSEC_ID_PMON);

    while ((dir = readdir(d)) != NULL) {
        if (dir->d_name[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", dir->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = pread(fd, buf, sizeof(buf), 0);
        close(fd);
        if (n < PCIE_CAP_START) continue;
        uint32_t off = find_dvsec_offset(buf, (size_t)n, INTEL_VENDOR_ID, 
            UNCORE_DISCOVERY_DVSEC_ID_PMON);
        if (off != 0) {
            found_count++;
            printf("Found PMON Discovery on Device: %s (Offset 0x%x)\n", dir->d_name, off);
        }
    }
    closedir(d);
    return found_count;
}

void* map_pmon_table(const char *bdf, int *mem_fd_out, uint64_t *phys_addr_out) {
    return map_pmon_table_from_bdf(bdf, mem_fd_out, phys_addr_out);
}

void unmap_pmon_table(void *table_ptr, uint64_t phys_addr, int mem_fd) {
    uint64_t page_mask = sysconf(_SC_PAGESIZE) - 1;
    uint64_t map_offset = phys_addr & page_mask;
    void *mapped_base = (void*)((uint8_t*)table_ptr - map_offset);
    munmap(mapped_base, UNCORE_DISCOVERY_MAP_SIZE + map_offset);
    close(mem_fd);
}

const char* get_access_type_string(uint64_t type) {
    switch (type) {
        case ACCESS_TYPE_MSR:    return "MSR";
        case ACCESS_TYPE_MMIO:   return "MMIO";
        case ACCESS_TYPE_PCICFG: return "PCICFG";
        default:                     return "Unknown";
    }
}

void print_global_discovery(const uncore_global_discovery_t *gbl) {
    if (!gbl) {
        printf("Global Discovery pointer is NULL.\n");
        return;
    }

    printf("====== Global Discovery Block ======\n");
    printf("Type:                   0x%02" PRIx64 "\n", gbl->type);
    printf("Stride:                 0x%02" PRIx64 " (%" PRIu64 " bytes)\n", gbl->stride, gbl->stride * 8);
    printf("Max Units:              %" PRIu64 "\n", gbl->max_units);
    printf("Access Type:            %s (0x%" PRIx64 ")\n", 
           get_access_type_string(gbl->access_type), gbl->access_type);
    printf("Global Control Addr:    0x%016" PRIx64 "\n", gbl->global_ctl_addr);
    printf("Global Ctr Stat Offset: 0x%" PRIx64 "\n", gbl->gbl_ctr_stat_offset);
    printf("Num Status Bits:        %" PRIu64 "\n", gbl->num_status_bits);
    printf("==================================\n");
}

void print_unit_discovery(const uncore_unit_discovery_t *unit) {
    if (!unit) {
        printf("Unit Discovery pointer is NULL.\n");
        return;
    }

    printf("------ Unit Discovery Block ------\n");
    printf("Unit Type:              0x%04" PRIx64 "\n", unit->unit_type);
    printf("Unit ID:                0x%04" PRIx64 "\n", unit->unit_id);
    printf("Access Type:            %s (0x%" PRIx64 ")\n", 
           get_access_type_string(unit->access_type), unit->access_type);
    printf("Num Regs:               %" PRIu64 "\n", unit->num_regs);
    printf("Control Offset:         0x%02" PRIx64 "\n", unit->ctl_offset);
    printf("Counter Offset:         0x%02" PRIx64 "\n", unit->ctr_offset);
    printf("Status Offset:          0x%02" PRIx64 "\n", unit->status_offset);
    printf("Bit Width:              %" PRIu64 "\n", unit->bit_width);
    printf("Unit Control Addr:      0x%016" PRIx64 "\n", unit->unit_ctl_addr);
    printf("Global Stat Position:   %" PRIu64 "\n", unit->global_stat_pos);
    printf("----------------------------------\n");
}

void dump_pmon_dvsec(void *table_ptr) {
    if (!table_ptr) return;
    uncore_global_discovery_t gbl;
    get_global_discovery(table_ptr, &gbl);

    print_global_discovery(&gbl);

    printf("\n--- Unit Discovery Blocks ---\n");
    for (uint32_t i = 1; i < gbl.max_units; i++) {
        uncore_unit_discovery_t unit;
        if (get_unit_discovery(table_ptr, i, &unit) == 0) {
            print_unit_discovery(&unit);
        }
    }
}

int get_global_discovery(void *table_ptr, uncore_global_discovery_t *global) {
    if (!table_ptr) return -1;
    uint64_t *ptr = (uint64_t *)table_ptr;
    uint64_t w0 = ptr[0];
    
    // Manual deserialization (Fixes bitfield ordering issues)
    global->type        = GET_FIELD(w0, GBL_TYPE_MASK, GBL_TYPE_SHIFT);
    global->stride      = GET_FIELD(w0, GBL_STRIDE_MASK, GBL_STRIDE_SHIFT);
    global->max_units   = GET_FIELD(w0, GBL_MAX_BLOCKS_MASK, GBL_MAX_BLOCKS_SHIFT);
    global->access_type = GET_FIELD(w0, GBL_ACCESS_TYPE_MASK, GBL_ACCESS_TYPE_SHIFT);
    global->global_ctl_addr = ptr[1];
    // Word 2 parsing can be added if needed
    return 0;
}

int get_unit_discovery(void *table_ptr, int unit_idx, uncore_unit_discovery_t *unit) {
    if (!table_ptr) return -1;

    uint64_t *gbl_ptr = (uint64_t *)table_ptr;
    uint32_t stride = GET_FIELD(gbl_ptr[0], GBL_STRIDE_MASK, GBL_STRIDE_SHIFT);
    uint32_t max_units = GET_FIELD(gbl_ptr[0], GBL_MAX_BLOCKS_MASK, GBL_MAX_BLOCKS_SHIFT);
    
    if (unit_idx < 1 || (uint32_t)unit_idx >= max_units) return -1;

    uint64_t *unit_raw = (uint64_t *)((uint8_t *)table_ptr + (unit_idx * stride * 8));
    
    // Check validity (if words are 0)
    if (unit_raw[0] == 0 && unit_raw[1] == 0) return -1;

    // Deserialize Word 0
    uint64_t w0 = unit_raw[0];
    unit->num_regs      = GET_FIELD(w0, UNIT_NUM_REGS_MASK, UNIT_NUM_REGS_SHIFT);
    unit->ctl_offset    = GET_FIELD(w0, UNIT_CTL_OFFSET_MASK, UNIT_CTL_OFFSET_SHIFT);
    unit->bit_width     = GET_FIELD(w0, UNIT_CTR_WIDTH_MASK, UNIT_CTR_WIDTH_SHIFT);
    unit->ctr_offset    = GET_FIELD(w0, UNIT_CTR_OFFSET_MASK, UNIT_CTR_OFFSET_SHIFT);
    unit->status_offset = GET_FIELD(w0, UNIT_STATUS_OFFSET_MASK, UNIT_STATUS_OFFSET_SHIFT);
    unit->access_type   = GET_FIELD(w0, UNIT_ACCESS_TYPE_MASK, UNIT_ACCESS_TYPE_SHIFT);

    // Word 1
    unit->unit_ctl_addr = unit_raw[1];

    // Word 2
    uint64_t w2 = unit_raw[2];
    unit->unit_type       = GET_FIELD(w2, UNIT_TYPE_MASK, UNIT_TYPE_SHIFT);
    unit->unit_id         = GET_FIELD(w2, UNIT_ID_MASK, UNIT_ID_SHIFT);
    unit->global_stat_pos = GET_FIELD(w2, UNIT_GBL_STAT_MASK, UNIT_GBL_STAT_SHIFT);

    return 0;
}

int get_units_by_type(void *table_ptr, uint16_t type_id, 
                      uint64_t *address_buffer, 
                      uint32_t *ctl_offset_buffer, 
                      uint32_t *ctr_offset_buffer, 
                      int max_count) {
    if (!table_ptr) return -1;

    uncore_global_discovery_t gbl;
    get_global_discovery(table_ptr, &gbl);
    
    int match_count = 0;

    for (int i = 1; (uint64_t)i < gbl.max_units; i++) {
        uncore_unit_discovery_t unit;
        if (get_unit_discovery(table_ptr, i, &unit) == 0) {
            if (unit.unit_type == type_id) {
                if (match_count < max_count) {
                    address_buffer[match_count] = unit.unit_ctl_addr;
                    ctl_offset_buffer[match_count] = (uint32_t)unit.ctl_offset;
                    ctr_offset_buffer[match_count] = (uint32_t)unit.ctr_offset;
                }
                match_count++;
            }
        }
    }
    return match_count;
}