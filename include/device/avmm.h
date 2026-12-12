/**
 * File: include/device/avmm.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2025-10-21
 * Description: 
    * AVMM (Avalon Memory Mapped) interface definitions.
 */
#ifndef __AVMM_H__
#define __AVMM_H__

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

/* ---------------------------------------------------------------------------
 * Raw MMIO accessors (moved here from the old include/common.h junk drawer).
 *
 * They live in the DEVICE header on purpose: MMIO is the device layer's only
 * business, and putting them here is what makes the rule below visible at the
 * point of use instead of buried in a doc.
 *
 * *** 64-BIT MMIO ONLY FOR TGEN AND CLST REGISTERS. ***
 *
 * A 32-bit access to a 4-byte-offset address produces byteenable=0xF0 on the
 * AVMM bus and is SILENTLY DROPPED: status bits read back 0 and control writes
 * are lost, with no error anywhere. Unless you are certain the target is not a
 * traffic-generator or CLST register, use rd64/wr64.
 *
 * Note wr64() is itself two 32-bit writes (low half first). That is correct
 * for the CAFU's AVMM slaves, which latch on the upper half -- it is not a
 * general-purpose 64-bit store.
 * ------------------------------------------------------------------------- */

static inline uint16_t rd16(const volatile void *base, off_t offs)
{
	return *(volatile uint16_t *)((volatile uint8_t *)base + offs);
}
static inline uint32_t rd32(const volatile void *base, off_t offs)
{
	return *(volatile uint32_t *)((volatile uint8_t *)base + offs);
}
static inline uint64_t rd64(const volatile void *base, off_t offs)
{
	return ((uint64_t) rd32(base, offs)) |
	       (((uint64_t) rd32(base, offs + 4)) << 32);
}

static inline void wr32(volatile void *base, off_t offs, uint32_t v)
{
	*(volatile uint32_t *)((volatile uint8_t *)base + offs) = v;
}
static inline void wr64(volatile void *base, off_t offs, uint64_t v)
{
	wr32(base, offs, (uint32_t)(v & 0xFFFFFFFFULL));
	wr32(base, offs + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFULL));
}

#define CFG_SIZE 4096
#define BAR2_MAP_LEN (1 << 21)  /* 2MB mapping for BAR2 */
#define AVMM_ADDR_MASK 0xFFFFFu 
#define AVMM_CFG_BIT_MASK (1u << 21)

// Example AVMM register in default csr monitor
#define EXAMPLE_AVMM_REG_OFFSET 0xE00u 
#define EXAMPLE_WRITE_ADDR_OFFSET 0x0000u
#define CAP_OFFSET 0x0008u
#define TIMESTAMP_OFFSET 0x0010u

struct avmm_cfg {
	int		fd;			/* open() on .../config */
	char	path[256];		/* cached sysfs path   */
	int		writable;		/* opened O_RDWR?      */
};

struct avmm_mem {
	int		fd;		/* fd on .../resourceN           */
	char		path[256];	/* cached sysfs path             */
	void		*base;		/* mmap'd BAR base               */
	size_t		len;		/* BAR length                    */
	int		writable;	/* opened RW?                    */
	int		bar_index;	/* which BAR (resourceN)         */
};

// ================== avmm cfg functions ==================
/* Open PF1 config file for BDF string "0000:bb:dd.f". writable!=0 -> RW. */
int avmm_cfg_open(struct avmm_cfg *c, const char *bdf, int writable);
/* Close handle, safe on unopened handles. */
void avmm_cfg_close(struct avmm_cfg *c);

/* 32/64-bit accesses at byte offset 'off' in config space. */
int avmm_cfg_read32(struct avmm_cfg *c, off_t off, uint32_t *val);
int avmm_cfg_write32(struct avmm_cfg *c, off_t off, uint32_t val);
int avmm_cfg_read64(struct avmm_cfg *c, off_t off, uint64_t *val);
int avmm_cfg_write64(struct avmm_cfg *c, off_t off, uint64_t val);

/* Optional helper: dump a range as hex (returns 0 on success). */
int avmm_cfg_hexdump(struct avmm_cfg *c, off_t off, size_t len);

// ================== avmm mem functions ==================
/* Open + mmap PF1 BAR "resource<bar_idx>". writable!=0 -> RW mapping. */
int avmm_mem_open(struct avmm_mem *m, const char *bdf, int bar_idx,
		  int writable);
		  
/* Unmap + close, safe on half-initialized handles. */
void avmm_mem_close(struct avmm_mem *m);

/* 32/64-bit MMIO at byte offset 'off' within the mapped BAR. */
int avmm_mem_read32(struct avmm_mem *m, off_t off, uint32_t *val);
int avmm_mem_write32(struct avmm_mem *m, off_t off, uint32_t val);
int avmm_mem_read64(struct avmm_mem *m, off_t off, uint64_t *val);
int avmm_mem_write64(struct avmm_mem *m, off_t off, uint64_t val);

/* Bulk copy helpers (safe sized memcpy to/from BAR). */
int avmm_mem_read(struct avmm_mem *m, off_t off, void *buf, size_t len);
int avmm_mem_write(struct avmm_mem *m, off_t off, const void *buf,
		   size_t len);

/* Optional: hex dump a range from the BAR (returns 0 on success). */
int avmm_mem_hexdump(struct avmm_mem *m, off_t off, size_t len);

// ================== version check ==================
/**
 * avmm_check_version - Read and print the FPGA image timestamp from BAR2.
 *
 * Opens BAR2 in read-only mode, reads the 64-bit version/timestamp stored at
 * CAP_OFFSET, prints it, then closes the BAR.  Call this at the start of
 * any test to confirm the expected FPGA image is loaded.
 *
 * @bdf: PCI BDF string, e.g. "0000:bd:00.1"
 *
 * Returns 0 on success, -1 on failure (open or read error).
 */
static inline int avmm_check_version(const char *bdf)
{
    struct avmm_mem m;
    uint64_t version;

    if (avmm_mem_open(&m, bdf, 2, 0) != 0) {
        fprintf(stderr, "[version] failed to open BAR2 for %s\n", bdf);
        return -1;
    }
    if (avmm_mem_read64(&m, TIMESTAMP_OFFSET, &version) != 0) {
        fprintf(stderr, "[version] failed to read VERSION register\n");
        avmm_mem_close(&m);
        return -1;
    }
    printf("[version] FPGA image timestamp: 0x%016lx\n", version);
    avmm_mem_close(&m);
    return 0;
}

#endif // __AVMM_H__