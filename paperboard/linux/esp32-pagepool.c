// SPDX-License-Identifier: GPL-2.0
/*
 * esp32-pagepool - contiguous memory for NOMMU Linux on the ESP32-S3, stitched from 64 KB PSRAM pages
 * by the external-memory MMU (PaperS3 port).
 *
 * Without an MMU every allocation must be physically contiguous, and memory fragments. The S3's
 * external-memory MMU maps PSRAM in 64 KB pages; core 0 (ESP-IDF) owns that table. A pool of 64 KB
 * PSRAM pages outside Linux's memory node (so Linux never uses them: no aliasing) is handed out by
 * this driver: mmap() takes any free pool pages, asks core 0 (IPC service, linux_mmu.c) to map them
 * at consecutive slots of a fixed window in the MMU hole Linux's boot leaves, zeroes them and returns
 * the window address. Closing the mapping unmaps the slots (core 0 writes back + invalidates the
 * cache range first) and frees the pages.
 *
 * Proof of concept: a misc device, /dev/pagepool, with NOMMU direct mapping (MAP_SHARED). NOMMU
 * merges shared mappings of one inode whose offset ranges overlap, so every live allocation needs its
 * own offset range; the offset is otherwise ignored.
 *
 * The request protocol is the flash service's (map_esp32.c): core 0 edits the MMU table with caches
 * off, so this side waits in RAM (__xipram) with IRQs off until core 0 is done.
 */

#include <linux/bitmap.h>
#include <linux/completion.h>
#include <linux/esp32-ipc-api.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mtd/xip.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#define PP_PAGE		0x10000u
#define PP_MAX_PAGES	64
#define PP_BATCH	16

enum { PP_STATE_IDLE, PP_STATE_READY, PP_STATE_DONE };
enum { PP_CMD_INFO, PP_CMD_MAP, PP_CMD_UNMAP };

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
};

struct pp_alloc {
	struct list_head node;
	unsigned long start;
	unsigned int slot, n;
	u8 page[PP_MAX_PAGES];
};

struct pagepool {
	void *ipc;
	u32 ipc_addr;
	struct esp32_ipc_mmu_cmd *cmd;
	struct completion *completion;
	struct mutex lock;
	u32 pool_base, pool_pages;
	u32 window, slots;
	DECLARE_BITMAP(page_used, PP_MAX_PAGES);
	DECLARE_BITMAP(slot_used, PP_MAX_PAGES);
	struct list_head allocs;
	unsigned long maps, unmaps, failures;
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

static int pp_map(struct pagepool *pp, unsigned int slot, const u8 *page, unsigned int n)
{
	unsigned int i, done = 0;
	int ret = 0;

	while (done < n && !ret) {
		unsigned int k = min_t(unsigned int, n - done, PP_BATCH);

		pp->cmd->code = PP_CMD_MAP;
		pp->cmd->slot = slot + done;
		pp->cmd->count = k;
		for (i = 0; i < k; ++i)
			pp->cmd->pages[i] = pp->pool_base + page[done + i] * PP_PAGE;
		ret = pp_io(pp);
		done += k;
	}
	return ret;
}

static int pp_unmap(struct pagepool *pp, unsigned int slot, unsigned int n)
{
	unsigned int done = 0;
	int ret = 0;

	while (done < n && !ret) {
		unsigned int k = min_t(unsigned int, n - done, PP_BATCH);

		pp->cmd->code = PP_CMD_UNMAP;
		pp->cmd->slot = slot + done;
		pp->cmd->count = k;
		ret = pp_io(pp);
		done += k;
	}
	return ret;
}

static void pp_release(struct pagepool *pp, struct pp_alloc *a)
{
	unsigned int i;

	if (pp_unmap(pp, a->slot, a->n)) {
		/* Leave slots and pages marked used: never hand out a slot core 0 still maps. */
		pp->failures++;
		pr_err("pagepool: unmap of slots %u+%u failed; leaking them\n", a->slot, a->n);
	} else {
		bitmap_clear(pp->slot_used, a->slot, a->n);
		for (i = 0; i < a->n; ++i)
			clear_bit(a->page[i], pp->page_used);
		pp->unmaps++;
	}
	list_del(&a->node);
	kfree(a);
}

static unsigned long pp_get_unmapped_area(struct file *file, unsigned long addr,
					  unsigned long len, unsigned long pgoff,
					  unsigned long flags)
{
	struct pagepool *pp = pp_global;
	struct pp_alloc *a;
	unsigned int n = DIV_ROUND_UP(len, PP_PAGE), i, page = 0;
	unsigned long slot;
	int ret;

	if (!pp || !len || n > pp->pool_pages || n > pp->slots)
		return -ENOMEM;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	mutex_lock(&pp->lock);
	slot = bitmap_find_next_zero_area(pp->slot_used, pp->slots, 0, n, 0);
	if (slot >= pp->slots || bitmap_weight(pp->page_used, pp->pool_pages) + n > pp->pool_pages) {
		mutex_unlock(&pp->lock);
		kfree(a);
		return -ENOMEM;
	}
	for (i = 0; i < n; ++i) {	/* any free pages: they need not be adjacent */
		page = find_next_zero_bit(pp->page_used, pp->pool_pages, page);
		a->page[i] = page++;
	}
	ret = pp_map(pp, slot, a->page, n);
	if (ret) {
		pp_unmap(pp, slot, n);	/* a partial map leaves some slots mapped */
		pp->failures++;
		mutex_unlock(&pp->lock);
		kfree(a);
		return -EIO;
	}
	bitmap_set(pp->slot_used, slot, n);
	for (i = 0; i < n; ++i)
		set_bit(a->page[i], pp->page_used);
	a->slot = slot;
	a->n = n;
	a->start = pp->window + slot * PP_PAGE;
	list_add(&a->node, &pp->allocs);
	pp->maps++;
	mutex_unlock(&pp->lock);
	memset((void *)a->start, 0, n * PP_PAGE);
	return a->start;
}

static void pp_vm_close(struct vm_area_struct *vma)
{
	struct pagepool *pp = pp_global;
	struct pp_alloc *a, *t;

	mutex_lock(&pp->lock);
	list_for_each_entry_safe(a, t, &pp->allocs, node)
		if (a->start == vma->vm_start) {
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
	char s[192];
	int n;

	mutex_lock(&pp->lock);
	n = scnprintf(s, sizeof(s),
		      "pool %u pages at 0x%08x, window 0x%08x %u slots; used pages %u slots %u; maps %lu unmaps %lu failures %lu\n",
		      pp->pool_pages, pp->pool_base, pp->window, pp->slots,
		      bitmap_weight(pp->page_used, pp->pool_pages),
		      bitmap_weight(pp->slot_used, pp->slots), pp->maps, pp->unmaps, pp->failures);
	mutex_unlock(&pp->lock);
	return simple_read_from_buffer(buf, count, ppos, s, n);
}

static const struct file_operations pp_fops = {
	.owner = THIS_MODULE,
	.read = pp_read,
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
	u32 pool[2];
	int ret;

	if (!pp)
		return -ENOMEM;
	mutex_init(&pp->lock);
	INIT_LIST_HEAD(&pp->allocs);
	ret = of_property_read_u32_array(pdev->dev.of_node, "esp,pool", pool, 2);
	if (ret)
		return ret;
	if ((pool[0] | pool[1]) & (PP_PAGE - 1))
		return -EINVAL;
	pp->pool_base = pool[0];
	pp->pool_pages = min_t(u32, pool[1] / PP_PAGE, PP_MAX_PAGES);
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
	dev_info(&pdev->dev, "%u x 64 KB pages at 0x%08x, window 0x%08x (%u slots)\n",
		 pp->pool_pages, pp->pool_base, pp->window, pp->slots);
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
