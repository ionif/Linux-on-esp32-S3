// SPDX-License-Identifier: GPL-2.0
/*
 * esp32-pagepool - contiguous memory for NOMMU Linux on the ESP32-S3, stitched from 64 KB PSRAM pages
 * by the external-memory MMU (PaperS3 port).
 *
 * Without an MMU every allocation must be physically contiguous, and memory fragments. The S3's
 * external-memory MMU maps PSRAM in 64 KB pages; core 0 (ESP-IDF) owns that table. mmap() takes 64 KB
 * blocks (order 4) from Linux's allocator wherever they are, asks core 0 (IPC service, linux_mmu.c)
 * to map them at consecutive slots of a fixed window in the MMU hole Linux's boot leaves, zeroes them
 * and returns the window address: contiguous memory without a contiguous block. Closing the mapping
 * unmaps the slots and gives the blocks back. Core 0 keeps the cache coherent across the two views
 * of each page (window, Linux's normal address); Linux doesn't touch a page while the pool owns it.
 * Those 64 KB blocks come from the same allocator as every small allocation, and enough small ones
 * split them all (2 MB free, nothing above 32 KB: the pool starved). So a reserved region (DT
 * "memory-region", kept out of Linux's allocator but in its address space: core 0 finds each page by
 * its Linux address) is used first, and blocks from Linux's allocator only when it is used up.
 *
 * Proof of concept: a misc device, /dev/pagepool, with NOMMU direct mapping (MAP_SHARED). NOMMU
 * merges shared mappings of one inode whose offset ranges overlap, so every live allocation needs its
 * own offset range; the offset is otherwise ignored.
 *
 * The request protocol is the flash service's (map_esp32.c): core 0 edits the MMU table with caches
 * off, so this side waits in RAM (__xipram) with IRQs off until core 0 is done.
 */

#include <linux/bitmap.h>
#include <linux/esp32-pagepool.h>
#include <linux/overflow.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/completion.h>
#include <linux/esp32-ipc-api.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mtd/xip.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#define PP_PAGE		0x10000u
#define PP_TRIES	16	/* for a block from Linux, each evicting some file cache */
#define PP_MAX_PAGES	112	/* window slots: core 0's linux_mmu.c, entries 0x110-0x17f */
#define PP_BATCH	16

enum { PP_STATE_IDLE, PP_STATE_READY, PP_STATE_DONE };
enum { PP_CMD_INFO, PP_CMD_MAP, PP_CMD_UNMAP, PP_CMD_SYNC_EXEC };

/* Shared with core 0 (linux_mmu.c); same layout on both sides. */
struct esp32_ipc_mmu_cmd {
	u32 code;
	u32 slot;
	u32 count;
	u32 local_state;	/* this side's state */
	u32 remote_state;	/* core 0's state */
	u32 result;
	u32 window;
	u32 window_size;
	u32 pages[PP_BATCH];
	u32 flags;		/* PP_FLAG_NOWB: skip cache write-backs */
	u32 cycles[3];		/* core-0 cycles per phase, see linux_mmu.c */
};
#define PP_FLAG_NOWB	1u
#define PP_FLAG_FAIL	2u	/* test: fail this request; map after (flags >> 8) pages */
#define PP_FLAG_CORE0MEM 4u	/* INFO: the DT reserves core0-mem (core 0's engine may use it) */

/* Which NOMMU mappings use the pool (mm/nommu.c): >= pool_min always, > fallback_min when no
 * contiguous block is free. Runtime-tunable for stress tests. */
static unsigned long pool_min = 65536, fallback_min = 16384;
module_param(pool_min, ulong, 0644);
module_param(fallback_min, ulong, 0644);
/* Failure injection (tests): fail_after = N fails the N-th request to core 0 from now (1 = the
 * next); a failing map maps fail_page pages first, so every rollback step can be reached. */
static int fail_after, fail_page;
module_param(fail_after, int, 0644);
module_param(fail_page, int, 0644);

/* Skip core 0's cache write-backs: a mapped page was free and is zeroed next, an unmapped one is
 * being freed, so their contents are garbage either way (invalidates still drop every line). */
static bool nowb = true;
module_param(nowb, bool, 0644);
MODULE_PARM_DESC(nowb, "skip cache write-backs on map/unmap (contents are garbage either way)");

/* Timing (cat /dev/pagepool; echo reset > /dev/pagepool). */
enum { T_ALLOC, T_MAPIPC, T_ZERO, T_UNMAPIPC, T_FREE, T_N };
static const char *const t_names[T_N] = { "alloc", "map ipc", "zero", "unmap ipc", "free" };

#define PP_ORDER	(16 - PAGE_SHIFT)	/* 64 KB blocks */

struct pp_alloc {
	struct list_head node;
	unsigned long start, end;
	unsigned long *freed;			/* kernel allocations: PAGE_SIZE pages already freed */
	unsigned int slot, n;
	bool kernel;				/* program memory via esp32_pagepool_alloc() */
	struct page *page[];
};

struct pagepool {
	void *ipc;
	u32 ipc_addr;
	struct esp32_ipc_mmu_cmd *cmd;
	struct completion *completion;
	struct mutex lock;
	u32 window, slots;
	DECLARE_BITMAP(slot_used, PP_MAX_PAGES);
	struct list_head allocs;
	unsigned long maps, unmaps, failures;
	unsigned long k_allocs, k_pages, k_fallbacks;	/* kernel API: live allocations, live 64 KB pages */
	unsigned long injected;			/* failures injected (fail_after) */
	u64 t_ns[T_N];
	u64 c_map[3], c_unmap[3];	/* core-0 cycles, summed */
	unsigned long n_mapcmd, n_unmapcmd, pages_mapped;
	unsigned long res_base;			/* reserved region (memory-region), 64 KB pages */
	unsigned int res_n;
	DECLARE_BITMAP(res_used, PP_MAX_PAGES);
	spinlock_t res_lock;
	unsigned long res_takes, buddy_takes;	/* pages taken from each */
	unsigned long late_takes, refused;	/* found only after evicting more cache; not found */
};

static struct pagepool *pp_global;

static void __xipram pp_io_iram(struct esp32_ipc_mmu_cmd *cmd)
{
	unsigned long flags;

	local_irq_save(flags);
	WRITE_ONCE(cmd->local_state, PP_STATE_READY);
	wmb();
	while (READ_ONCE(cmd->remote_state) != PP_STATE_DONE)
		rmb();
	local_irq_restore(flags);
}

static int pp_io(struct pagepool *pp)
{
	struct esp32_ipc_mmu_cmd *cmd = pp->cmd;
	int ret;

	WRITE_ONCE(cmd->remote_state, PP_STATE_IDLE);
	WRITE_ONCE(cmd->local_state, PP_STATE_IDLE);
	wmb();
	ret = esp32_ipc_tx(pp->ipc, pp->ipc_addr, cmd, NULL);
	if (ret)
		return ret;
	while (READ_ONCE(cmd->remote_state) == PP_STATE_IDLE)
		rmb();
	if (READ_ONCE(cmd->remote_state) != PP_STATE_READY)
		return -EINVAL;
	pp_io_iram(cmd);
	return cmd->result ? -EIO : 0;
}

static int pp_cmd(struct pagepool *pp, u32 code, unsigned int slot, struct page **page, unsigned int n)
{
	unsigned int i, done = 0;
	int ret = 0;

	while (done < n && !ret) {
		unsigned int k = min_t(unsigned int, n - done, PP_BATCH);

		pp->cmd->code = code;
		pp->cmd->slot = slot + done;
		pp->cmd->count = k;
		pp->cmd->flags = nowb ? PP_FLAG_NOWB : 0;
		if (fail_after > 0 && --fail_after == 0) {
			pp->cmd->flags |= PP_FLAG_FAIL | (clamp(fail_page, 0, (int)k) << 8);
			pp->injected++;
		}
		for (i = 0; i < k; ++i)
			pp->cmd->pages[i] = (u32)page_address(page[done + i]);
		ret = pp_io(pp);
		if (!ret) {
			u64 *c = code == PP_CMD_MAP ? pp->c_map : pp->c_unmap;

			for (i = 0; i < 3; ++i)
				c[i] += pp->cmd->cycles[i];
			if (code == PP_CMD_MAP)
				pp->n_mapcmd++, pp->pages_mapped += k;
			else
				pp->n_unmapcmd++;
		}
		done += k;
	}
	return ret;
}

/* A 64 KB page: the reserved region first, then a block from Linux's allocator. */
static struct page *pp_take(struct pagepool *pp)
{
	struct page *page;
	unsigned long i;
	int tries;

	spin_lock(&pp->res_lock);
	i = find_first_zero_bit(pp->res_used, pp->res_n);
	if (i < pp->res_n) {
		__set_bit(i, pp->res_used);
		pp->res_takes++;
		spin_unlock(&pp->res_lock);
		return virt_to_page((void *)(pp->res_base + i * PP_PAGE));
	}
	pp->buddy_takes++;
	spin_unlock(&pp->res_lock);
	/*
	 * One try evicts only a little of the file cache, often not enough to empty a whole block, and
	 * loading a program has just filled that cache. Go on for a while before refusing.
	 */
	for (tries = 0; tries < PP_TRIES; ++tries) {
		page = alloc_pages(GFP_KERNEL | __GFP_NOWARN | __GFP_NORETRY, PP_ORDER);
		if (page) {
			if (tries)
				pp->late_takes++;
			return page;
		}
		if (fatal_signal_pending(current))
			break;
		cond_resched();
	}
	pp->refused++;
	return NULL;
}

static void pp_give(struct pagepool *pp, struct page *page)
{
	unsigned long a = (unsigned long)page_address(page);

	if (pp->res_n && a >= pp->res_base && a < pp->res_base + pp->res_n * PP_PAGE) {
		spin_lock(&pp->res_lock);
		__clear_bit((a - pp->res_base) / PP_PAGE, pp->res_used);
		spin_unlock(&pp->res_lock);
	} else {
		__free_pages(page, PP_ORDER);
	}
}

static void pp_free_blocks(struct pagepool *pp, struct pp_alloc *a, unsigned int n)
{
	while (n)
		pp_give(pp, a->page[--n]);
}

static void pp_release(struct pagepool *pp, struct pp_alloc *a)
{
	u64 t0 = ktime_get_ns(), t1;
	int ret = pp_cmd(pp, PP_CMD_UNMAP, a->slot, a->page, a->n);

	t1 = ktime_get_ns();
	pp->t_ns[T_UNMAPIPC] += t1 - t0;
	if (ret) {
		/* Leave slots used and blocks unfreed: never reuse memory core 0 may still map. */
		pp->failures++;
		pr_err("pagepool: unmap of slots %u+%u failed; leaking them\n", a->slot, a->n);
	} else {
		bitmap_clear(pp->slot_used, a->slot, a->n);
		pp_free_blocks(pp, a, a->n);
		pp->t_ns[T_FREE] += ktime_get_ns() - t1;
		pp->unmaps++;
	}
	list_del(&a->node);
	bitmap_free(a->freed);
	kfree(a);
}

/* Take n 64 KB blocks wherever they are and map them at consecutive window slots. */
static struct pp_alloc *pp_alloc_map(struct pagepool *pp, unsigned long len, bool kernel)
{
	struct pp_alloc *a;
	unsigned int n = DIV_ROUND_UP(len, PP_PAGE), i;
	unsigned long slot;
	u64 t0 = ktime_get_ns(), t1, t2;
	int ret;

	if (!len || n > pp->slots)
		return ERR_PTR(-ENOMEM);
	a = kzalloc(struct_size(a, page, n), GFP_KERNEL);
	if (!a)
		return ERR_PTR(-ENOMEM);
	if (kernel) {	/* NOMMU frees head, tail or middle pieces in any order */
		a->freed = bitmap_zalloc(n * (PP_PAGE >> PAGE_SHIFT), GFP_KERNEL);
		if (!a->freed) {
			kfree(a);
			return ERR_PTR(-ENOMEM);
		}
	}
	for (i = 0; i < n; ++i) {	/* 64 KB blocks wherever they are: they need not be adjacent */
		a->page[i] = pp_take(pp);
		if (!a->page[i]) {
			pp_free_blocks(pp, a, i);
			bitmap_free(a->freed);
			kfree(a);
			return ERR_PTR(-ENOMEM);
		}
	}
	t1 = ktime_get_ns();
	mutex_lock(&pp->lock);
	slot = bitmap_find_next_zero_area(pp->slot_used, pp->slots, 0, n, 0);
	if (slot >= pp->slots) {
		mutex_unlock(&pp->lock);
		pp_free_blocks(pp, a, n);
		bitmap_free(a->freed);
		kfree(a);
		return ERR_PTR(-ENOMEM);
	}
	ret = pp_cmd(pp, PP_CMD_MAP, slot, a->page, n);
	t2 = ktime_get_ns();
	if (ret) {
		/* A partial map leaves some slots mapped: unmap all, and keep the blocks if that fails. */
		if (pp_cmd(pp, PP_CMD_UNMAP, slot, a->page, n)) {
			bitmap_set(pp->slot_used, slot, n);
			pr_err("pagepool: cleanup unmap failed; leaking slots %lu+%u\n", slot, n);
		} else {
			pp_free_blocks(pp, a, n);
		}
		pp->failures++;
		mutex_unlock(&pp->lock);
		bitmap_free(a->freed);
		kfree(a);
		return ERR_PTR(-EIO);
	}
	bitmap_set(pp->slot_used, slot, n);
	a->slot = slot;
	a->n = n;
	a->kernel = kernel;
	a->start = pp->window + slot * PP_PAGE;
	a->end = a->start + n * PP_PAGE;
	list_add(&a->node, &pp->allocs);
	pp->maps++;
	if (kernel) {
		pp->k_allocs++;
		pp->k_pages += n;
	}
	pp->t_ns[T_ALLOC] += t1 - t0;
	pp->t_ns[T_MAPIPC] += t2 - t1;
	mutex_unlock(&pp->lock);
	return a;
}

static unsigned long pp_get_unmapped_area(struct file *file, unsigned long addr,
					  unsigned long len, unsigned long pgoff,
					  unsigned long flags)
{
	struct pagepool *pp = pp_global;
	struct pp_alloc *a;
	u64 t;

	if (!pp)
		return -ENOMEM;
	a = pp_alloc_map(pp, len, false);
	if (IS_ERR(a))
		return PTR_ERR(a);
	t = ktime_get_ns();
	memset((void *)a->start, 0, a->n * PP_PAGE);
	pp->t_ns[T_ZERO] += ktime_get_ns() - t;
	return a->start;
}

/*
 * Kernel API for NOMMU program memory (mm/nommu.c, do_mmap_private / free_page_series). Memory is
 * not zeroed here: do_mmap() clears anonymous mappings and file mappings are read over it. The
 * window is on the data bus: never for executable mappings.
 */
unsigned long esp32_pagepool_min_len(void)
{
	return READ_ONCE(pool_min);
}

unsigned long esp32_pagepool_fallback_len(void)
{
	return READ_ONCE(fallback_min);
}

bool esp32_pagepool_owns(unsigned long addr)
{
	struct pagepool *pp = READ_ONCE(pp_global);

	return pp && addr >= pp->window && addr < pp->window + pp->slots * PP_PAGE;
}

void *esp32_pagepool_alloc(unsigned long len, unsigned long *top)
{
	struct pagepool *pp = READ_ONCE(pp_global);
	struct pp_alloc *a;

	if (!pp)
		return NULL;
	a = pp_alloc_map(pp, len, true);
	if (IS_ERR(a)) {
		pp->k_fallbacks++;
		return NULL;
	}
	*top = a->end;
	return (void *)a->start;
}

/*
 * Program text: core 0 writes [addr, addr+len) back from the data cache and invalidates its
 * instruction-bus alias (pages[0] = address, pages[1] = length). Firmware without the command answers
 * "unknown" (result 4): remembered, and the caller keeps the data-bus address as before.
 */
static bool sync_unsupported;
static unsigned long sync_calls, sync_bytes;

int esp32_pagepool_sync_exec(unsigned long addr, unsigned long len)
{
	struct pagepool *pp = READ_ONCE(pp_global);
	int ret;

	if (!pp || READ_ONCE(sync_unsupported))
		return -ENODEV;
	if (addr < 0x3c000000UL || len > 0x3e000000UL - addr)
		return -EINVAL;
	mutex_lock(&pp->lock);
	pp->cmd->code = PP_CMD_SYNC_EXEC;
	pp->cmd->slot = 0;
	pp->cmd->count = 0;
	pp->cmd->flags = 0;
	pp->cmd->pages[0] = addr;
	pp->cmd->pages[1] = len;
	ret = pp_io(pp);
	if (ret && pp->cmd->result == 4) {
		WRITE_ONCE(sync_unsupported, true);
		pr_warn("pagepool: core 0 can't sync program text (old firmware): RAM programs can't run\n");
		ret = -EOPNOTSUPP;
	} else if (!ret) {
		sync_calls++;
		sync_bytes += len;
	}
	mutex_unlock(&pp->lock);
	return ret;
}

/*
 * Free [from, to) of a kernel allocation. NOMMU may free a region's head, tail or a middle piece
 * first (munmap of part of a mapping); a bitmap records the freed PAGE_SIZE pages and the
 * allocation is released (unmapped, blocks freed) once every page is. Returns the number of
 * PAGE_SIZE pages released (for mmap_pages_allocated), 0 while some of it is still live.
 */
long esp32_pagepool_free(unsigned long from, unsigned long to)
{
	struct pagepool *pp = READ_ONCE(pp_global);
	struct pp_alloc *a;
	long released = 0;

	if (!pp)
		return 0;
	mutex_lock(&pp->lock);
	list_for_each_entry(a, &pp->allocs, node) {
		unsigned int pages = a->n * (PP_PAGE >> PAGE_SHIFT);

		if (!a->kernel || from < a->start || from >= a->end)
			continue;
		to = min(to, a->end);
		bitmap_set(a->freed, (from - a->start) >> PAGE_SHIFT,
			   (PAGE_ALIGN(to) - from) >> PAGE_SHIFT);
		if (bitmap_full(a->freed, pages)) {
			released = (long)a->n * (PP_PAGE >> PAGE_SHIFT);
			pp->k_allocs--;
			pp->k_pages -= a->n;
			pp_release(pp, a);
		}
		break;
	}
	mutex_unlock(&pp->lock);
	return released;
}

static void pp_vm_close(struct vm_area_struct *vma)
{
	struct pagepool *pp = pp_global;
	struct pp_alloc *a, *t;

	mutex_lock(&pp->lock);
	list_for_each_entry_safe(a, t, &pp->allocs, node)
		if (!a->kernel && a->start == vma->vm_start) {
			pp_release(pp, a);
			break;
		}
	mutex_unlock(&pp->lock);
}

static const struct vm_operations_struct pp_vm_ops = {
	.close = pp_vm_close,
};

static int pp_mmap(struct file *file, struct vm_area_struct *vma)
{
	vma->vm_ops = &pp_vm_ops;
	return 0;
}

static unsigned int pp_mmap_capabilities(struct file *file)
{
	return NOMMU_MAP_DIRECT | NOMMU_MAP_READ | NOMMU_MAP_WRITE;
}

static ssize_t pp_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct pagepool *pp = pp_global;
	char s[896];
	int n, i;

	mutex_lock(&pp->lock);
	n = scnprintf(s, sizeof(s),
		      "window 0x%08x %u slots; used slots %u; maps %lu unmaps %lu failures %lu; nowb %d\n"
		      "program memory: %lu allocations, %lu KB live, %lu fell back to normal memory; injected %lu\n",
		      pp->window, pp->slots, bitmap_weight(pp->slot_used, pp->slots),
		      pp->maps, pp->unmaps, pp->failures, nowb,
		      pp->k_allocs, pp->k_pages * 64, pp->k_fallbacks, pp->injected);
	n += scnprintf(s + n, sizeof(s) - n,
		       "reserved region: %u of %u pages used; pages taken: %lu reserved, %lu from Linux (%lu late, %lu refused)\n",
		       bitmap_weight(pp->res_used, pp->res_n), pp->res_n, pp->res_takes, pp->buddy_takes, pp->late_takes, pp->refused);
	n += scnprintf(s + n, sizeof(s) - n, "per mapping (us):");
	for (i = 0; i < T_N; ++i)
		n += scnprintf(s + n, sizeof(s) - n, " %s %llu", t_names[i],
			       div_u64(pp->t_ns[i], 1000 * (i < T_UNMAPIPC ? max(pp->maps, 1ul) : max(pp->unmaps, 1ul))));
	n += scnprintf(s + n, sizeof(s) - n,
		       "\ncore 0 per page (us): map: flush %llu mmu %llu inval %llu; unmap: window %llu mmu %llu inval %llu\n",
		       div_u64(pp->c_map[0], 240 * max(pp->pages_mapped, 1ul)),
		       div_u64(pp->c_map[1], 240 * max(pp->pages_mapped, 1ul)),
		       div_u64(pp->c_map[2], 240 * max(pp->pages_mapped, 1ul)),
		       div_u64(pp->c_unmap[0], 240 * max(pp->pages_mapped, 1ul)),
		       div_u64(pp->c_unmap[1], 240 * max(pp->pages_mapped, 1ul)),
		       div_u64(pp->c_unmap[2], 240 * max(pp->pages_mapped, 1ul)));
	n += scnprintf(s + n, sizeof(s) - n, "program text synced for the instruction bus: %lu times, %lu KB%s\n",
		       sync_calls, sync_bytes >> 10, sync_unsupported ? " (firmware can't: off)" : "");
	mutex_unlock(&pp->lock);
	return simple_read_from_buffer(buf, count, ppos, s, n);
}

static ssize_t pp_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct pagepool *pp = pp_global;
	char s[8] = "";

	if (copy_from_user(s, buf, min(count, sizeof(s) - 1)))
		return -EFAULT;
	if (strncmp(s, "reset", 5))
		return -EINVAL;
	mutex_lock(&pp->lock);
	memset(pp->t_ns, 0, sizeof(pp->t_ns));
	memset(pp->c_map, 0, sizeof(pp->c_map));
	memset(pp->c_unmap, 0, sizeof(pp->c_unmap));
	pp->maps = pp->unmaps = pp->failures = 0;
	pp->n_mapcmd = pp->n_unmapcmd = pp->pages_mapped = 0;
	mutex_unlock(&pp->lock);
	return count;
}

static const struct file_operations pp_fops = {
	.owner = THIS_MODULE,
	.read = pp_read,
	.write = pp_write,
	.mmap = pp_mmap,
	.get_unmapped_area = pp_get_unmapped_area,
	.mmap_capabilities = pp_mmap_capabilities,
	.llseek = noop_llseek,
};

static struct miscdevice pp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "pagepool",
	.fops = &pp_fops,
};

static int pp_rx(void *p, void *data)
{
	struct pagepool *pp = p;

	pp->cmd = data;
	complete(pp->completion);
	return 1;
}

static int pp_probe(struct platform_device *pdev)
{
	struct pagepool *pp = devm_kzalloc(&pdev->dev, sizeof(*pp), GFP_KERNEL);
	DECLARE_COMPLETION_ONSTACK(completion);
	int ret;

	if (!pp)
		return -ENOMEM;
	mutex_init(&pp->lock);
	spin_lock_init(&pp->res_lock);
	INIT_LIST_HEAD(&pp->allocs);
	{	/* optional reserved region: whole 64 KB pages, at most one per window slot */
		struct device_node *np = of_parse_phandle(pdev->dev.of_node, "memory-region", 0);
		struct reserved_mem *rmem = np ? of_reserved_mem_lookup(np) : NULL;

		of_node_put(np);
		if (rmem && !(rmem->base & (PP_PAGE - 1))) {
			pp->res_base = (unsigned long)phys_to_virt(rmem->base);
			pp->res_n = min_t(unsigned long, rmem->size / PP_PAGE, PP_MAX_PAGES);
		}
	}
	ret = of_property_read_u32(pdev->dev.of_node, "reg", &pp->ipc_addr);
	if (ret)
		return ret;
	pp->completion = &completion;
	pp->ipc = platform_get_drvdata(to_platform_device(pdev->dev.parent));
	ret = esp32_ipc_register_rx(pp->ipc, pp->ipc_addr, pp, pp_rx, NULL);
	if (ret < 0)
		return ret;
	while (esp32_ipc_tx(pp->ipc, pp->ipc_addr, NULL, NULL) != 0)
		;
	wait_for_completion(&completion);
	if (!pp->cmd)
		return -ENOMEM;

	pp->cmd->code = PP_CMD_INFO;
	/*
	 * Core 0's slice of PSRAM (DT reserved-memory "core0-mem", 64 KB at 0x3dff0000): its display
	 * engine keeps its pixel-mode plane there instead of its scarce internal SRAM - only once this
	 * request says the reservation exists (an older kernel would hand those pages to programs).
	 */
	{
		struct device_node *c0 = of_find_node_by_name(NULL, "core0-mem");
		struct reserved_mem *r0 = c0 ? of_reserved_mem_lookup(c0) : NULL;

		of_node_put(c0);
		pp->cmd->flags = r0 && r0->base <= 0x3dff0000 && r0->base + r0->size == 0x3e000000 ?
			PP_FLAG_CORE0MEM | (r0->base <= 0x3dfc0000 ? 8u /* 256 KB: full-screen pixel mode */ : 0) |
			(r0->base <= 0x3dfa0000 ? 16u /* 384 KB: + grey planes */ : 0) : 0;
	}
	ret = pp_io(pp);
	if (ret || !pp->cmd->window) {
		dev_err(&pdev->dev, "core 0 has no MMU window (firmware without linux_mmu.c?)\n");
		return ret ? ret : -ENODEV;
	}
	pp->window = pp->cmd->window;
	pp->slots = min_t(u32, pp->cmd->window_size / PP_PAGE, PP_MAX_PAGES);
	pp_global = pp;
	ret = misc_register(&pp_misc);
	if (ret) {
		pp_global = NULL;
		return ret;
	}
	dev_info(&pdev->dev, "window 0x%08x, %u slots of 64 KB; reserved %u pages at 0x%08lx\n",
		 pp->window, pp->slots, pp->res_n, pp->res_base);
	return 0;
}

static const struct of_device_id pp_match[] = {
	{ .compatible = "esp,esp32-ipc-mmu" },
	{ }
};
MODULE_DEVICE_TABLE(of, pp_match);

static struct platform_driver pp_driver = {
	.probe = pp_probe,
	.driver = {
		.name = "esp32-pagepool",
		.of_match_table = pp_match,
	},
};
module_platform_driver(pp_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ESP32-S3 PSRAM page pool stitched by the external-memory MMU");
