/**
 * File: tests/smoke/avmm_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2025-11-24
 * Description: Smoke test for avmm
 *
 * PASS CRITERION (exit code, not eyeball):
 *   1. PF1 config space opens, and BAR2 mmaps.
 *   2. The RTL TIMESTAMP register (BAR2 offset 0x0010, avmm.h) reads back a
 *      value that is neither 0 nor all-ones.
 *        all-ones = the BAR is mapped but nothing answers on the AVMM bus
 *                   (the mapping returns the bus float, not a register);
 *        zero     = the fabric is dead / the CAFU is not in the image.
 *      Any other value is a plausible 64'hYYYY_MMDD_HHMM build tag.
 *
 * Deliberately NOT asserted (see tests/smoke/README.md):
 *   - the EXAMPLE_AVMM_REG and BAR2[0x000] write-then-read-back values. It
 *     is not established that either is a plain RW scratchpad, so a mismatch
 *     would not be a reliable failure signal.
 *   - the BAR2[0x004] access, which the original comment marks "should fail".
 *     That is the 32-bit-access-to-a-4-byte-offset trap being demonstrated on
 *     purpose; its exact read-back has never been pinned down.
 */

// test for example

#include <stdio.h>
#include "device/avmm.h"

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

static int verdict(void)
{
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}

int main() {
    struct avmm_cfg c;
    struct avmm_mem m;
    uint32_t v = 0;
	uint64_t dw = 0;
    // test example avmm cfg
	// 0000:bd:00.1 for pf1
    if (avmm_cfg_open(&c, "0000:bd:00.1", 1) != 0)
        FAILF("avmm_cfg_open(0000:bd:00.1, PF1 config) expected 0, got failure "
              "— run as root and check the device is present");
    avmm_cfg_read32(&c, EXAMPLE_AVMM_REG_OFFSET, &v);
    printf("Read EXAMPLE AVMM REG: 0x%08x\n", v);
    avmm_cfg_write32(&c, EXAMPLE_AVMM_REG_OFFSET, 0x12345678);
    avmm_cfg_read32(&c, EXAMPLE_AVMM_REG_OFFSET, &v);
    printf("Read EXAMPLE AVMM REG: 0x%08x\n", v);

    avmm_cfg_read32(&c, EXAMPLE_AVMM_REG_OFFSET+4, &v);
	printf("Read EXAMPLE AVMM REG+4: 0x%08x\n", v);
    avmm_cfg_close(&c);

    // test example write addr
    if (avmm_mem_open(&m, "0000:bd:00.1", 2, 1)) {
		perror("avmm_mem_open");
		FAILF("avmm_mem_open(BAR2) expected 0, got failure — PCIe COMMAND "
		      "needs Memory-Space+Bus-Master: sudo setpci -s 0000:bd:00.1 "
		      "COMMAND=0x006");
		return verdict();
	}

	// test default write addr
	avmm_mem_read32(&m, EXAMPLE_WRITE_ADDR_OFFSET, &v);
	printf("BAR2[0x000] = 0x%08x\n", v);
	avmm_mem_write32(&m, EXAMPLE_WRITE_ADDR_OFFSET, 0x12345678);
	avmm_mem_read32(&m, EXAMPLE_WRITE_ADDR_OFFSET, &v);
	printf("BAR2[0x000] = 0x%08x\n", v);
    // write addr +4, should fail
    avmm_mem_read32(&m, EXAMPLE_WRITE_ADDR_OFFSET+4, &v);
	printf("BAR2[0x004] = 0x%08x\n", v);
	avmm_mem_write32(&m, EXAMPLE_WRITE_ADDR_OFFSET+4, 0x12345678);
	avmm_mem_read32(&m, EXAMPLE_WRITE_ADDR_OFFSET+4, &v);
	printf("BAR2[0x004] = 0x%08x\n", v);
	// /* Optional dump */
	// avmm_mem_hexdump(&m, 0x0, 64);

	printf("=======================================\n");
	/* NOTE: the label below says 0x008, but TIMESTAMP_OFFSET is 0x0010.
	 * The label is left as-is on purpose so this test's stdout stays
	 * byte-identical to every previous run; see tests/smoke/README.md. */
    if (avmm_mem_read64(&m, TIMESTAMP_OFFSET, &dw) != 0) {
        FAILF("avmm_mem_read64(BAR2 + 0x%04x, TIMESTAMP) expected 0, got a "
              "read error", TIMESTAMP_OFFSET);
    }
	printf("version check:\n");
    printf("BAR2[0x008] = 0x%016lx\n", dw);

    if (dw == 0ULL) {
        FAILF("TIMESTAMP (BAR2 + 0x%04x) expected a build tag "
              "(64'hYYYY_MMDD_HHMM), got 0x0 — dead AVMM fabric, or no CAFU "
              "in this bitstream", TIMESTAMP_OFFSET);
    } else if (dw == ~0ULL) {
        FAILF("TIMESTAMP (BAR2 + 0x%04x) expected a build tag "
              "(64'hYYYY_MMDD_HHMM), got 0x%016llx — the BAR is mapped but "
              "nothing answers on the AVMM bus", TIMESTAMP_OFFSET,
              (unsigned long long)dw);
    }

	avmm_mem_close(&m);
	return verdict();
}
