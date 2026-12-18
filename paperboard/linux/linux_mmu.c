// linux_mmu.c - core-0 MMU service for Linux's 64 KB page pool (PaperS3).
//
// Linux has no MMU for its own memory, so every program needs physically contiguous blocks and memory
// fragments. The ESP32-S3's external-memory MMU maps PSRAM in 64 KB pages; ESP-IDF on core 0 owns
// that table. This service lets Linux stitch scattered 64 KB pool pages into one contiguous range:
//   - the window is a fixed part of the MMU hole Linux's boot leaves: init_linux_mmap() (core 0)
//     writes the MMU table directly - entries 0x00-0xff become flash (ESP-IDF's own, then Linux's
//     XIP kernel/rootfs), 0x100 is a guard page (linux_ll_esp32s3.c), 0x101-0x17f stay invalid, 0x180-0x1ff are Linux's 8 MB PSRAM. esp_mm
//     doesn't know about those writes, so it can't be asked for a window. The pool uses entries
//     0x110-0x17f (7 MB at 0x3d100000; data bus), clear of mmu-run's 0x100-0x10b, and refuses to
//     map over an entry that isn't invalid;
//   - on request it maps PSRAM pages (given by their Linux address) at chosen 64 KB slots of the
//     window, or unmaps slots. The pages come from Linux's own allocator (64 KB blocks taken on
//     demand), so each also has its normal address in Linux's PSRAM view: before a map that range is
//     written back + invalidated (nothing dirty there can later overwrite data written through the
//     window), and after an unmap it is invalidated again (no line prefetched meanwhile survives into
//     Linux's reuse of the page). Linux doesn't touch a page while the pool owns it.
// The same sequence as esp_mm's own mapping: MMU table edits happen with caches disabled and the
// other CPU parked (Linux spins in IRAM with IRQs off during the request, like the flash service:
// g_spi_flash_skip_ipc), and the window range is written back + invalidated before an unmap (no
// dirty line of the old page can land in the next page mapped there) and invalidated after a map.
// Pool pages are CPU-only program data: no DMA, no esp_cache_msync needed.
//
// SYNC_EXEC: program text Linux loaded into PSRAM runs at the instruction-bus alias (+0x06000000, the
// same MMU entries): write the data cache back, invalidate the instruction cache there.
// IPC address 3, protocol like linux_flash.c: Linux first sends NULL and gets a command block back;
// then it fills the block, sends it, waits for READY, sets its own READY and spins until DONE.
#include "sdkconfig.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_mmu_map.h"
#include "esp_private/cache_utils.h"
#include "soc/ext_mem_defs.h"   // DR_REG_MMU_TABLE, MMU_INVALID (0x4000: what init_linux_mmap leaves in the hole)
#include "esp32s3/rom/cache.h"
#include "hal/mmu_hal.h"
#include "hal/cache_hal.h"
#include "hal/cache_ll.h"
#include "linux_ipc.h"

#define ESP_IPC_MMU_ADDR 3
#define MMU_POOL_PAGE    0x10000u
#define MMU_FIRST_ENTRY  0x110u
#define MMU_ENTRIES      0x70u                  // 112 slots of 64 KB = 7 MB
#define MMU_WINDOW       (0x3c000000u + MMU_FIRST_ENTRY * MMU_POOL_PAGE)
#define MMU_WINDOW_SIZE  (MMU_ENTRIES * MMU_POOL_PAGE)

enum { MMU_STATE_IDLE, MMU_STATE_READY, MMU_STATE_DONE };
enum { MMU_CMD_INFO, MMU_CMD_MAP, MMU_CMD_UNMAP, MMU_CMD_SYNC_EXEC };

// Shared with Linux (drivers/misc/esp32-pagepool.c); both sides keep this layout.
struct esp32_ipc_mmu_cmd {
    uint32_t code;
    uint32_t slot;          // first 64 KB slot of the window
    uint32_t count;         // number of slots / pages
    uint32_t local_state;   // Linux's view: its own state; core 0 writes remote_state
    uint32_t remote_state;
    uint32_t result;        // 0 = OK
    uint32_t window;        // INFO: window virtual base
    uint32_t window_size;   // INFO: window size in bytes
    uint32_t pages[16];     // MAP/UNMAP: Linux address of each PSRAM page (64 KB aligned)
    uint32_t flags;         // MMU_FLAG_NOWB: skip cache write-backs (contents are garbage either way)
    uint32_t cycles[3];     // core-0 cycles per phase (map: flush normal view, MMU, window inval;
                            // unmap: window, MMU, normal-view inval)
};
#define MMU_FLAG_NOWB 1u   // map: the page was free and is zeroed next; unmap: it is being freed
#define MMU_FLAG_FAIL 2u   // test (Linux's fail_after): fail this request; a map maps (flags >> 8) pages first
#define MMU_FLAG_CORE0MEM 4u   // INFO: Linux's DT reserves core0-mem (64 KB at 0x3dff0000) for core 0
#define MMU_FLAG_CORE0FULL 8u  // INFO: ...and it is 256 KB from 0x3dfc0000 (full-screen pixel mode)
#define MMU_FLAG_CORE0GREY 16u // INFO: ...and 384 KB from 0x3dfa0000 (two more planes: 4-level grey)

// Set when the running kernel's pool driver says core0-mem is reserved (pb_console.c puts the display
// engine's pixel-mode plane there). RAM, so false again on every boot.
bool g_linux_core0_mem;
bool g_linux_core0_full;   // the 256 KB slice (pb_console.c's full-screen planes)
bool g_linux_core0_grey;   // the 384 KB slice (pb_console.c's grey planes too)

static uint32_t s_window, s_window_size;

extern int g_spi_flash_skip_ipc;

static void IRAM_ATTR NOINLINE_ATTR mmu_map_pages(uint32_t vaddr, const uint32_t* paddr, uint32_t n)
{
    spi_flash_disable_interrupts_caches_and_other_cpu();
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t len = 0;
        mmu_hal_map_region(0, MMU_TARGET_PSRAM0, vaddr + i * MMU_POOL_PAGE, paddr[i], MMU_POOL_PAGE, &len);
    }
    cache_bus_mask_t bus = cache_ll_l1_get_bus(0, vaddr, n * MMU_POOL_PAGE);
    cache_ll_l1_enable_bus(0, bus);
    spi_flash_enable_interrupts_caches_and_other_cpu();
}

static void IRAM_ATTR NOINLINE_ATTR mmu_unmap_pages(uint32_t vaddr, uint32_t n)
{
    spi_flash_disable_interrupts_caches_and_other_cpu();
    mmu_hal_unmap_region(0, vaddr, n * MMU_POOL_PAGE);
    spi_flash_enable_interrupts_caches_and_other_cpu();
}

static uint32_t mmu_do(volatile struct esp32_ipc_mmu_cmd* cmd)
{
    uint32_t code = cmd->code, slot = cmd->slot, n = cmd->count;
    if (code == MMU_CMD_INFO) {
        g_linux_core0_mem = (cmd->flags & MMU_FLAG_CORE0MEM) != 0;
        g_linux_core0_full = g_linux_core0_mem && (cmd->flags & MMU_FLAG_CORE0FULL) != 0;
        g_linux_core0_grey = g_linux_core0_full && (cmd->flags & MMU_FLAG_CORE0GREY) != 0;
        cmd->window = s_window;
        cmd->window_size = s_window_size;
        return s_window ? 0 : 1;
    }
    if (code == MMU_CMD_SYNC_EXEC) {
        // Program text Linux loaded into PSRAM through the data bus (pages[0] = address, pages[1] =
        // length) runs at the instruction-bus alias of the same MMU entries (+0x06000000): write the
        // data cache back to PSRAM, then drop whatever the instruction cache holds there (an earlier
        // program, or a page mapped at that pool slot before).
        uint32_t a = cmd->pages[0], len = cmd->pages[1], c0 = esp_cpu_get_cycle_count();
        if (a < DRAM0_CACHE_ADDRESS_LOW || len > DRAM0_CACHE_ADDRESS_HIGH - a || !len)
            return 2;
        Cache_WriteBack_Addr(a, len);
        Cache_Invalidate_Addr(a + (IRAM0_CACHE_ADDRESS_LOW - DRAM0_CACHE_ADDRESS_LOW), len);
        cmd->cycles[0] = esp_cpu_get_cycle_count() - c0;
        cmd->cycles[1] = cmd->cycles[2] = 0;
        return 0;
    }
    if (!s_window || !n || n > 16 || slot + n > s_window_size / MMU_POOL_PAGE)
        return 2;
    uint32_t vaddr = s_window + slot * MMU_POOL_PAGE;
    if (code == MMU_CMD_MAP) {
        uint32_t paddr[16];
        if (cmd->flags & MMU_FLAG_FAIL) {   // injected: map only the first k pages, then fail
            uint32_t k = (cmd->flags >> 8) & 0xff;
            n = k < n ? k : n;
        }
        for (uint32_t i = 0; i < n; ++i)   // only into free slots of our window
            if (((volatile uint32_t*)DR_REG_MMU_TABLE)[MMU_FIRST_ENTRY + slot + i] != MMU_INVALID)
                return 5;
        for (uint32_t i = 0; i < n; ++i) {
            esp_paddr_t p = 0;
            mmu_target_t t;
            uint32_t a = cmd->pages[i];
            if ((a & (MMU_POOL_PAGE - 1)) || esp_mmu_vaddr_to_paddr((void*)a, &p, &t) != ESP_OK ||
                t != MMU_TARGET_PSRAM0)
                return 3;
            paddr[i] = p;
        }
        uint32_t nowb = cmd->flags & MMU_FLAG_NOWB, c0 = esp_cpu_get_cycle_count(), c1, c2;
        for (uint32_t i = 0; i < n; ++i) {   // Linux's own view of the page: nothing of it may linger
            if (!nowb) Cache_WriteBack_Addr(cmd->pages[i], MMU_POOL_PAGE);
            Cache_Invalidate_Addr(cmd->pages[i], MMU_POOL_PAGE);
        }
        c1 = esp_cpu_get_cycle_count();
        if (n)
            mmu_map_pages(vaddr, paddr, n);
        c2 = esp_cpu_get_cycle_count();
        if (n)
            cache_hal_invalidate_addr(vaddr, n * MMU_POOL_PAGE);
        cmd->cycles[0] = c1 - c0;
        cmd->cycles[1] = c2 - c1;
        cmd->cycles[2] = esp_cpu_get_cycle_count() - c2;
        return (cmd->flags & MMU_FLAG_FAIL) ? 6 : 0;
    }
    if (code == MMU_CMD_UNMAP) {
        if (cmd->flags & MMU_FLAG_FAIL)     // injected: leave the slots mapped
            return 7;
        uint32_t nowb = cmd->flags & MMU_FLAG_NOWB, c0 = esp_cpu_get_cycle_count(), c1, c2;
        if (!nowb)   // ROM; cache_hal's writeback is compiled out here
            Cache_WriteBack_Addr(vaddr, n * MMU_POOL_PAGE);
        Cache_Invalidate_Addr(vaddr, n * MMU_POOL_PAGE);   // no dirty line of these pages survives
        c1 = esp_cpu_get_cycle_count();
        mmu_unmap_pages(vaddr, n);
        c2 = esp_cpu_get_cycle_count();
        for (uint32_t i = 0; i < n; ++i)    // drop anything prefetched into Linux's view meanwhile
            if (!(cmd->pages[i] & (MMU_POOL_PAGE - 1)))
                Cache_Invalidate_Addr(cmd->pages[i], MMU_POOL_PAGE);
        cmd->cycles[0] = c1 - c0;
        cmd->cycles[1] = c2 - c1;
        cmd->cycles[2] = esp_cpu_get_cycle_count() - c2;
        return 0;
    }
    return 4;
}

static void esp_mmu_rx(void* p, void* data)
{
    (void)p;
    if (!data) {
        struct esp32_ipc_mmu_cmd* cmd = calloc(1, sizeof(*cmd));
        esp_ipc_tx(ESP_IPC_MMU_ADDR, 0, cmd);
        return;
    }
    volatile struct esp32_ipc_mmu_cmd* cmd = data;
    cmd->remote_state = MMU_STATE_READY;
    while (cmd->local_state != MMU_STATE_READY)
        __asm__ volatile("memw" ::: "memory");
    g_spi_flash_skip_ipc = 1;   // Linux (the other CPU) is parked in IRAM until DONE
    uint32_t r = mmu_do(cmd);
    g_spi_flash_skip_ipc = 0;
    cmd->result = r;
    __asm__ volatile("memw" ::: "memory");
    cmd->remote_state = MMU_STATE_DONE;
}

void esp_linux_mmu_init(void)
{
    // The hole only exists once init_linux_mmap() has run (Linux boot); INFO checks it then.
    s_window = MMU_WINDOW;
    s_window_size = MMU_WINDOW_SIZE;
    esp_ipc_register_rx(ESP_IPC_MMU_ADDR, NULL, esp_mmu_rx, NULL);
}

// pbmem: free (invalid) entries in the pool window and in the whole hole 0x100-0x17f.
void esp_linux_mmu_stats(unsigned* pool_free, unsigned* hole_free)
{
    volatile uint32_t* t = (volatile uint32_t*)DR_REG_MMU_TABLE;
    unsigned a = 0, b = 0;
    for (unsigned i = 0x100; i < 0x180; ++i) {
        if (t[i] != MMU_INVALID) continue;
        ++b;
        if (i >= MMU_FIRST_ENTRY) ++a;
    }
    *pool_free = a;
    *hole_free = b;
}
