#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "platform/plat_msr.h"

// Helper to open the MSR file for a specific CPU
// Returns 0 on success, -1 on failure.
int open_msr_fd(int* fd, uint32_t cpu) {
    char filename[64];
    snprintf(filename, sizeof(filename), "/dev/cpu/%u/msr", cpu);
    
    *fd = open(filename, O_RDWR);
    if (*fd < 0) {
        perror("open_msr_fd: Failed to open MSR file");
        return -1;
    }
    return 0;
}

// Helper to write to an MSR
// Returns 0 on success, -1 on failure.
int write_msr(int fd, uint32_t msr_addr, uint64_t value) {
    if (pwrite(fd, &value, sizeof(value), msr_addr) != sizeof(value)) {
        perror("write_msr: Failed to write MSR");
        return -1;
    }
    return 0;
}

// Helper to read from an MSR
// Returns the 64-bit value. Returns 0 on error (and prints message).
uint64_t read_msr(int fd, uint32_t msr_addr) {
    uint64_t data = 0;
    if (pread(fd, &data, sizeof(data), msr_addr) != sizeof(data)) {
        perror("read_msr: Failed to read MSR");
        return 0;
    }
    return data;
}

// Global Control: Freeze or Unfreeze all units
// Uses Read-Modify-Write to preserve other global settings if they exist.
void pmon_freeze_all(int fd, int freeze) {
    // Assuming PMON_GBL_CTL is Read/Write
    uint64_t val = read_msr(fd, PMON_GBL_CTL_FRZ_ALL_ADDR);
    
    if (freeze) {
        val |= PMON_GBL_CTL_FRZ_ALL_MASK;  // Set bit to Freeze
    } else {
        val &= ~PMON_GBL_CTL_FRZ_ALL_MASK; // Clear bit to Unfreeze
    }
    
    write_msr(fd, PMON_GBL_CTL_FRZ_ALL_ADDR, val);
}

// Reset Unit Counters
// Note: This register is typically Write-Only. Writing this mask 
// will trigger the reset. It effectively writes 0 to the Freeze bit (unfreezing).
void pmon_reset_counters(int fd, uint32_t msr_addr) {
    uint64_t val = PMON_UNIT_CTL_RST_CTRS_MASK;
    write_msr(fd, msr_addr, val);
}

// Reset Unit Control Registers
// Note: This register is typically Write-Only.
void pmon_reset_controls(int fd, uint32_t msr_addr) {
    uint64_t val = PMON_UNIT_CTL_RST_CTL_MASK;
    write_msr(fd, msr_addr, val);
}
