/* SPDX-License-Identifier: GPL-2.0 */
/*
 * esp32-pagepool: NOMMU program memory stitched from 64 KB blocks by the ESP32-S3's external-memory
 * MMU (drivers/misc/esp32-pagepool.c). Used by mm/nommu.c for private/anonymous mappings.
 */
#ifndef _LINUX_ESP32_PAGEPOOL_H
#define _LINUX_ESP32_PAGEPOOL_H

#include <linux/types.h>

#ifdef CONFIG_ESP32_PAGEPOOL
/* Contiguous memory of at least len bytes (64 KB granularity), not zeroed; *top = its end. */
void *esp32_pagepool_alloc(unsigned long len, unsigned long *top);
/* Free [from, to); returns PAGE_SIZE pages released (0 while part of the allocation is live). */
long esp32_pagepool_free(unsigned long from, unsigned long to);
/* Is addr in the pool's window (memory without struct pages)? */
bool esp32_pagepool_owns(unsigned long addr);
#else
static inline void *esp32_pagepool_alloc(unsigned long len, unsigned long *top) { return NULL; }
static inline long esp32_pagepool_free(unsigned long from, unsigned long to) { return 0; }
static inline bool esp32_pagepool_owns(unsigned long addr) { return false; }
#endif

#endif
