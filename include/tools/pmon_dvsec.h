/**
 * File: include/tools/pmon_dvsec.h
 * Description: Definitions for Intel Uncore PMON Discovery DVSEC.
 */

#ifndef __PMON_DVSEC_H__
#define __PMON_DVSEC_H__

#include <stdint.h>

#define INTEL_VENDOR_ID             0x8086
#define UNCORE_DISCOVERY_DVSEC_ID_PMON 0x1

#define UNCORE_DISCOVERY_DVSEC_OFFSET  0x08 
#define UNCORE_DISCOVERY_BIR_OFFSET    0x0C 
#define UNCORE_DISCOVERY_BIR_MASK      0x7
#define UNCORE_DISCOVERY_BAR_OFFSET_MASK 0xFFFFFFF8
#define UNCORE_DISCOVERY_MAP_SIZE      0x80000 

// --- Clean Structs for User Access (Deserialized) ---

// Global Discovery (Section 1.9.1)
typedef struct {
    // Word 0 Fields
    uint64_t type;         // Bits 0-7
    uint64_t stride;       // Bits 8-15
    uint64_t max_units;    // Bits 16-25
    uint64_t access_type;  // Bits 61-63
    
    // Word 1
    uint64_t global_ctl_addr; 

    // Word 2
    uint64_t gbl_ctr_stat_offset; // Bits 0-7
    uint64_t num_status_bits;     // Bits 8-23
} uncore_global_discovery_t;


// Unit Discovery (Section 1.9.2)
typedef struct {
    // Word 0
    uint64_t num_regs;     // Bits 0-7
    uint64_t ctl_offset;   // Bits 8-15
    uint64_t bit_width;    // Bits 16-23
    uint64_t ctr_offset;   // Bits 24-31
    uint64_t status_offset;// Bits 32-39
    uint64_t access_type;  // Bits 61-63

    // Word 1
    uint64_t unit_ctl_addr;

    // Word 2
    uint64_t unit_type;       // Bits 0-15
    uint64_t unit_id;         // Bits 16-31
    uint64_t global_stat_pos; // Bits 32-47
} uncore_unit_discovery_t;


#define ACCESS_TYPE_MSR 0b0
#define ACCESS_TYPE_MMIO 0b01
#define ACCESS_TYPE_PCICFG 0b10
const char* get_access_type_string(uint64_t type);

void print_global_discovery(const uncore_global_discovery_t *gbl);
void print_unit_discovery(const uncore_unit_discovery_t *unit);

int find_pmon_discovery_bdf(void);

void* map_pmon_table(const char *bdf, int *mem_fd_out, uint64_t *phys_addr_out);
void unmap_pmon_table(void *table_ptr, uint64_t phys_addr, int mem_fd);

void dump_pmon_dvsec(void *table_ptr);

// These functions populate the structs above
int get_global_discovery(void *table_ptr, uncore_global_discovery_t *global);
int get_unit_discovery(void *table_ptr, int unit_idx, uncore_unit_discovery_t *unit);
int get_units_by_type(void *table_ptr, uint16_t type_id, 
                      uint64_t *address_buffer, 
                      uint32_t *ctl_offset_buffer, 
                      uint32_t *ctr_offset_buffer, 
                      int max_count);

#endif // __PMON_DVSEC_H__