/**
 * File: src/device/avmm.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2025-10-21
 * Description: 
    * AVMM (Avalon Memory Mapped) interface implementation.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/mman.h>

#include "device/avmm.h"

#include "device/avmm.h"



int avmm_cfg_open(struct avmm_cfg *c, const char *bdf, int writable)
{
	int flags;

	if (!c || !bdf)
		return -EINVAL;

	memset(c, 0, sizeof(*c));

	int m = snprintf(c->path, sizeof(c->path),
            "/sys/bus/pci/devices/%s/config", bdf);

	if (m < 0 || (size_t)m >= sizeof(c->path))
		return -ENAMETOOLONG;

	flags = writable ? (O_RDWR) : (O_RDONLY);
	/* O_CLOEXEC avoids leaking fd into children. */
	flags |= O_CLOEXEC;

	c->fd = open(c->path, flags);
	if (c->fd < 0)
		return -errno;

	c->writable = writable;
    
	return 0;
}

void avmm_cfg_close(struct avmm_cfg *c)
{
	if (!c)
		return;
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
}

/* Ensure aligned and in range for 32-bit config ops. */
static int __check_off32(off_t off)
{
	if ((off & 0x3) != 0)
		return -EINVAL;
	/* Linux exposes 4KB config space; guard a bit. */
	if (off < 0 || off > 0x0FFC)
		return -EINVAL;
	return 0;
}

int avmm_cfg_read32(struct avmm_cfg *c, off_t off, uint32_t *val)
{
	ssize_t n;
	int ret;

	if (!c || c->fd < 0 || !val)
		return -EINVAL;

	ret = __check_off32(off);
	if (ret)
		return ret;

	n = pread(c->fd, val, sizeof(*val), off);
	if (n != (ssize_t)sizeof(*val))
		return n < 0 ? -errno : -EIO;

	return 0;
}

int avmm_cfg_write32(struct avmm_cfg *c, off_t off, uint32_t val)
{
	ssize_t n;
	int ret;

	if (!c || c->fd < 0)
		return -EINVAL;
	if (!c->writable)
		return -EPERM;

	ret = __check_off32(off);
	if (ret)
		return ret;

	n = pwrite(c->fd, &val, sizeof(val), off);
	if (n != (ssize_t)sizeof(val))
		return n < 0 ? -errno : -EIO;

	/* read back once to flush posted paths on some systems */
	{ uint32_t _rb; if (pread(c->fd, &_rb, sizeof(_rb), off) < 0) {} }
	return 0;
}

int avmm_cfg_read64(struct avmm_cfg *c, off_t off, uint64_t *val)
{
	uint32_t lo, hi;
	int ret;

	if (!c || !val)
		return -EINVAL;
	/* 64-bit must be 8-byte aligned */
	if ((off & 0x7) != 0)
		return -EINVAL;

	ret = avmm_cfg_read32(c, off, &lo);
	if (ret)
		return ret;

	ret = avmm_cfg_read32(c, off + 4, &hi);
	if (ret)
		return ret;

	*val = ((uint64_t)hi << 32) | lo;
	return 0;
}

int avmm_cfg_write64(struct avmm_cfg *c, off_t off, uint64_t val)
{
	int ret;

	if (!c)
		return -EINVAL;
	if ((off & 0x7) != 0)
		return -EINVAL;

	/* Little-endian: write low dword, then high dword. */
	ret = avmm_cfg_write32(c, off, (uint32_t)(val & 0xFFFFFFFFu));
	if (ret)
		return ret;

	ret = avmm_cfg_write32(c, off + 4, (uint32_t)(val >> 32));
	if (ret)
		return ret;

	return 0;
}

int avmm_cfg_hexdump(struct avmm_cfg *c, off_t off, size_t len)
{
	unsigned char buf[256];
	size_t done = 0;

	if (!c || c->fd < 0)
		return -EINVAL;

	while (done < len) {
		size_t chunk = len - done;

		if (chunk > sizeof(buf))
			chunk = sizeof(buf);

		ssize_t n = pread(c->fd, buf, chunk, off + done);
		if (n <= 0)
			return n < 0 ? -errno : -EIO;

		for (ssize_t i = 0; i < n; i++) {
			if ((i % 16) == 0)
				printf("%08lx: ", (unsigned long)(off + done + i));
			printf("%02x ", buf[i]);
			if ((i % 16) == 15)
				printf("\n");
		}
		if ((n % 16) != 0)
			printf("\n");

		done += (size_t)n;
	}
	return 0;
}

// ================= avmm mem functions ==================
/* Strict 32/64-bit alignment helps avoid bus faults on some platforms. */
static inline int __chk32(off_t off, size_t maplen)
{
	if ((off & 0x3) || off < 0 || (size_t)off + 4 > maplen)
		return -EINVAL;
	return 0;
}
static inline int __chk64(off_t off, size_t maplen)
{
	if ((off & 0x7) || off < 0 || (size_t)off + 8 > maplen)
		return -EINVAL;
	return 0;
}
static inline int __chkblk(off_t off, size_t len, size_t maplen)
{
	if (off < 0 || (size_t)off + len > maplen)
		return -EINVAL;
	return 0;
}

int avmm_mem_open(struct avmm_mem *m, const char *bdf, int bar_idx,
		  int writable)
{
	int flags, rc;
	struct stat st;

	if (!m || !bdf || bar_idx < 0)
		return -EINVAL;

	memset(m, 0, sizeof(*m));
	m->fd = -1;
	m->base = MAP_FAILED;
	m->bar_index = bar_idx;

	rc = snprintf(m->path, sizeof(m->path),
		      "/sys/bus/pci/devices/%s/resource%d", bdf, bar_idx);
	if (rc < 0 || (size_t)rc >= sizeof(m->path))
		return -ENAMETOOLONG;

	flags = (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_SYNC;
	m->fd = open(m->path, flags);
	if (m->fd < 0)
		return -errno;

	if (fstat(m->fd, &st) < 0) {
		rc = -errno;
		close(m->fd);
		m->fd = -1;
		return rc;
	}
	m->len = BAR2_MAP_LEN;

	int prot = PROT_READ | (writable ? PROT_WRITE : 0);
	m->base = mmap(NULL, m->len, prot,
				MAP_SHARED, m->fd, 0);
	if (m->base == MAP_FAILED) {
		rc = -errno;
		close(m->fd);
		m->fd = -1;
		return rc;
	}

	m->writable = writable;
	return 0;
}

void avmm_mem_close(struct avmm_mem *m)
{
	if (!m)
		return;
	if (m->base && m->base != MAP_FAILED) {
		munmap(m->base, m->len);
		m->base = MAP_FAILED;
	}
	if (m->fd >= 0) {
		close(m->fd);
		m->fd = -1;
	}
	m->len = 0;
}

int avmm_mem_read32(struct avmm_mem *m, off_t off, uint32_t *val)
{
	if (!m || !val || !m->base)
		return -EINVAL;
	if (__chk32(off, m->len))
		return -EINVAL;

	volatile uint32_t *p = (volatile uint32_t *)((char *)m->base + off);
	/* Compiler barrier to keep order wrt other MMIO. */
	__sync_synchronize();
	*val = *p;
	return 0;
}

int avmm_mem_write32(struct avmm_mem *m, off_t off, uint32_t val)
{
	if (!m || !m->base)
		return -EINVAL;
	if (!m->writable)
		return -EPERM;
	if (__chk32(off, m->len))
		return -EINVAL;

	volatile uint32_t *p = (volatile uint32_t *)((char *)m->base + off);
	*p = val;
	/* Read back once to flush posted write paths. */
	(void)*p;
	return 0;
}

int avmm_mem_read64(struct avmm_mem *m, off_t off, uint64_t *val)
{
	if (!m || !val || !m->base)
		return -EINVAL;
	if (__chk64(off, m->len))
		return -EINVAL;

	volatile uint64_t *p = (volatile uint64_t *)((char *)m->base + off);
	__sync_synchronize();
	*val = *p;
	return 0;
}

int avmm_mem_write64(struct avmm_mem *m, off_t off, uint64_t val)
{
	if (!m || !m->base)
		return -EINVAL;
	if (!m->writable)
		return -EPERM;
	if (__chk64(off, m->len))
		return -EINVAL;

	volatile uint64_t *p = (volatile uint64_t *)((char *)m->base + off);
	*p = val;
	(void)*p;
	return 0;
}

int avmm_mem_read(struct avmm_mem *m, off_t off, void *buf, size_t len)
{
	if (!m || !buf || !m->base)
		return -EINVAL;
	if (__chkblk(off, len, m->len))
		return -EINVAL;

	memcpy(buf, (char *)m->base + off, len);
	return 0;
}

int avmm_mem_write(struct avmm_mem *m, off_t off, const void *buf, size_t len)
{
	if (!m || !buf || !m->base)
		return -EINVAL;
	if (!m->writable)
		return -EPERM;
	if (__chkblk(off, len, m->len))
		return -EINVAL;

	memcpy((char *)m->base + off, buf, len);
	/* Touch last dword to force a readback on the same cache line. */
	if (len >= 4) {
		volatile uint32_t *p =
			(volatile uint32_t *)((char *)m->base + off + len - 4);
		(void)*p;
	}
	return 0;
}

int avmm_mem_hexdump(struct avmm_mem *m, off_t off, size_t len)
{
	if (!m || !m->base)
		return -EINVAL;
	if (__chkblk(off, len, m->len))
		return -EINVAL;

	const unsigned char *p = (const unsigned char *)m->base + off;
	for (size_t i = 0; i < len; i++) {
		if ((i & 0xf) == 0)
			printf("%08lx: ",
			       (unsigned long)(off + (off_t)i));
		printf("%02x ", p[i]);
		if ((i & 0xf) == 0xf)
			printf("\n");
	}
	if ((len & 0xf) != 0)
		printf("\n");
	return 0;
}

