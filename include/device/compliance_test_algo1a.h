/**
 * File: include/device/compliance_test_algo1a.h
 * Description: Interface for running CXL Compliance Algorithm 1a
 */

#ifndef __COMPLIANCE_TEST_ALGO1A_H__
#define __COMPLIANCE_TEST_ALGO1A_H__

#include <stdint.h>

// Algo 1a Configuration Structure
typedef struct {
    char *bdf;              // FPGA BDF (e.g. "0000:bd:00.0") Note: Algo1a typically uses BAR0
    unsigned Y;             // Address increment (default 64)
    uint64_t P;             // Pattern (default 0xdeadbeaf)
    unsigned S;             // Set offset
    unsigned N;             // Set size
    unsigned M;             // Set number
    unsigned L;             // Loop number (255 for near-infinite, or specific count)
    unsigned timeout_s;     // Timeout in seconds
    uint64_t phys_addr_start; // Physical Address of STARTADDR1
    uint64_t phys_addr_wb;    // Physical Address of WRITEBACKADDR1
} algo1a_config_t;

// Run the algorithm. Returns 0 on success, non-zero on failure.
// This function blocks until the algorithm finishes or times out.
int run_algo1a(algo1a_config_t *cfg);

#endif // __COMPLIANCE_TEST_ALGO1A_H__