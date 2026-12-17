/* SPDX-License-Identifier: GPL-2.0 */
/*
 * esp32-pagepool: NOMMU program memory stitched from 64 KB blocks by the ESP32-S3's external-memory
 * MMU (drivers/misc/esp32-pagepool.c). Used by mm/nommu.c for private/anonymous mappings.
 */
#ifndef _LINUX_ESP32_PAGEPOOL_H
#define _LINUX_ESP32_PAGEPOOL_H

#include <linux/types.h>
#include <linux/errno.h>

/*
 * Program text loaded into PSRAM runs at the instruction-bus alias of its data-bus address: the S3's
 * one MMU table serves both buses (entry i: 0x3C000000 + i*64K and 0x42000000 + i*64K), and only the
 * instruction bus can fetch. Linux's RAM (0x3d800000) and the pool window (0x3d100000) are seen for
 * execution at +0x06000000; flash (0x42000000-0x42ffffff, XIP) is left alone.
 */
#define ESP32_IBUS_OFFSET	0x06000000UL
#define ESP32_IBUS_RAM_LO	0x43100000UL
#define ESP32_IBUS_RAM_HI	0x44000000UL
static inline bool esp32_is_ibus_ram(unsigned long a)
{
	return a >= ESP32_IBUS_RAM_LO && a < ESP32_IBUS_RAM_HI;
}
/* An address (or the end of a range, which may be ESP32_IBUS_RAM_HI) in its data-bus view. */
static inline unsigned long esp32_ibus_to_dbus(unsigned long a)
{
	return a >= ESP32_IBUS_RAM_LO && a <= ESP32_IBUS_RAM_HI ? a - ESP32_IBUS_OFFSET : a;
}

#ifdef CONFIG_ESP32_PAGEPOOL
/*
 * Make [addr, addr+len) (data-bus PSRAM, just written) executable at addr + ESP32_IBUS_OFFSET: core 0
 * writes the data cache back and drops the instruction cache's lines there. 0, or an error (no
 * pool driver, or core 0's firmware predates the command).
 */
int esp32_pagepool_sync_exec(unsigned long addr, unsigned long len);
/* Contiguous memory of at least len bytes (64 KB granularity), not zeroed; *top = its end. */
void *esp32_pagepool_alloc(unsigned long len, unsigned long *top);
/* Free [from, to); returns PAGE_SIZE pages released (0 while part of the allocation is live). */
long esp32_pagepool_free(unsigned long from, unsigned long to);
/* Is addr in the pool's window (memory without struct pages)? */
bool esp32_pagepool_owns(unsigned long addr);
/* Mappings of at least this size use the pool (0: pool not ready). */
unsigned long esp32_pagepool_min_len(void);
/* Mappings above this size fall back to the pool when no contiguous block is free. */
unsigned long esp32_pagepool_fallback_len(void);
#else
static inline void *esp32_pagepool_alloc(unsigned long len, unsigned long *top) { return NULL; }
static inline long esp32_pagepool_free(unsigned long from, unsigned long to) { return 0; }
static inline bool esp32_pagepool_owns(unsigned long addr) { return false; }
static inline unsigned long esp32_pagepool_min_len(void) { return ~0UL; }
static inline unsigned long esp32_pagepool_fallback_len(void) { return ~0UL; }
static inline int esp32_pagepool_sync_exec(unsigned long addr, unsigned long len) { return -ENODEV; }
#endif

#endif
