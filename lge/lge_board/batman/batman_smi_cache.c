// SPDX-License-Identifier: GPL-2.0-only
/*
 * Batman LGU: borrow an idle VIDC heap for discardable file pages.
 * SMI is below PHYS_OFFSET and requires an explicit bus vote. It must
 * never contain the sole copy of a page or enter the buddy allocator.
 */
#include <linux/cleancache.h>
#include <linux/crc32.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/jhash.h>
#include <linux/reboot.h>
#include <linux/suspend.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <asm/cacheflush.h>
#include <asm/outercache.h>
#include <mach/msm_bus.h>
#include "board_lge_325.h"

#ifdef BATMAN_SMI_CACHE
/* Direct mapping keeps reclaim bounded even with the mapping lock held. */
struct smi_tag {
	struct cleancache_filekey key;
	pgoff_t index;
	int pool;
	u32 crc;
	u32 epoch;
	bool written;
};

static DEFINE_MUTEX(owner_lock);
static DEFINE_SPINLOCK(cache_lock);
static atomic_t next_pool = ATOMIC_INIT(0);
static unsigned long smi_base, smi_size;
static unsigned int bus_id;
static bool heap_idle, suspended, registered;
static struct smi_tag *tags;
static unsigned int slots;
static void *window;
static u32 epochs[4096];
static unsigned long last_access;
static bool busy;

/* Never call the sleeping bus API from page reclaim. */
static void smi_bandwidth(struct work_struct *work);
static DECLARE_DELAYED_WORK(bandwidth_work, smi_bandwidth);

static void smi_touch(void)
{
	last_access = jiffies;
	if (!busy) {
		busy = true;
		schedule_delayed_work(&bandwidth_work, 0);
	}
}

static void smi_bandwidth(struct work_struct *work)
{
	bool boost;

	mutex_lock(&owner_lock);
	if (window) {
		spin_lock_irq(&cache_lock);
		boost = time_before(jiffies, last_access + HZ / 4);
		busy = boost;
		spin_unlock_irq(&cache_lock);
		msm_bus_scale_client_update_request(bus_id, boost ? 2 : 1);
		if (boost)
			schedule_delayed_work(&bandwidth_work, HZ / 4);
	}
	mutex_unlock(&owner_lock);
}

static int smi_init_fs(size_t size)
{
	if (size != PAGE_SIZE || atomic_read(&next_pool) == INT_MAX)
		return -1;
	return atomic_inc_return(&next_pool);
}

static int smi_init_shared(char *uuid, size_t size)
{
	return -1;
}

static u32 smi_hash(int pool, const struct cleancache_filekey *key)
{
	return jhash2(key->u.key, CLEANCACHE_KEY_MAX, pool);
}

static struct smi_tag *smi_find(int pool, const struct cleancache_filekey *key,
				pgoff_t index)
{
	u32 hash = smi_hash(pool, key);
	struct smi_tag *tag = &tags[(hash + index) % slots];

	if (tag->pool != pool || tag->index != index ||
	    tag->epoch != epochs[hash % ARRAY_SIZE(epochs)] ||
	    memcmp(&tag->key, key, sizeof(*key)))
		return NULL;
	return tag;
}

static void smi_put(int pool, struct cleancache_filekey key, pgoff_t index,
		    struct page *page)
{
	unsigned long flags;
	struct smi_tag *tag;
	u32 hash, slot;
	void *src;

	spin_lock_irqsave(&cache_lock, flags);
	if (!window)
		goto out;
	hash = smi_hash(pool, &key);
	slot = (hash + index) % slots;
	tag = &tags[slot];
	tag->pool = 0;
	if (!S_ISREG(page->mapping->host->i_mode) ||
	    PageDirty(page) || PageWriteback(page))
		goto out;

	smi_touch();
	src = kmap_atomic(page);
	tag->crc = crc32_le(~0U, src, PAGE_SIZE);
	memcpy(window + (slot << PAGE_SHIFT), src, PAGE_SIZE);
	kunmap_atomic(src);
	tag->written = true;
	tag->key = key;
	tag->index = index;
	tag->epoch = epochs[hash % ARRAY_SIZE(epochs)];
	tag->pool = pool;
out:
	spin_unlock_irqrestore(&cache_lock, flags);
}

static int smi_get(int pool, struct cleancache_filekey key, pgoff_t index,
		   struct page *page)
{
	unsigned long flags;
	struct smi_tag *tag;
	void *src, *dst;
	int ret = -1;

	spin_lock_irqsave(&cache_lock, flags);
	if (!window)
		goto out;
	tag = smi_find(pool, &key, index);
	if (!tag)
		goto out;
	tag->pool = 0;
	smi_touch();
	src = window + ((tag - tags) << PAGE_SHIFT);
	if (crc32_le(~0U, src, PAGE_SIZE) != tag->crc)
		goto out;
	dst = kmap_atomic(page);
	memcpy(dst, src, PAGE_SIZE);
	kunmap_atomic(dst);
	ret = 0;
out:
	spin_unlock_irqrestore(&cache_lock, flags);
	if (!ret)
		flush_dcache_page(page);
	return ret;
}

static void smi_invalidate_page(int pool, struct cleancache_filekey key,
				pgoff_t index)
{
	unsigned long flags;
	struct smi_tag *tag;

	spin_lock_irqsave(&cache_lock, flags);
	if (window) {
		tag = smi_find(pool, &key, index);
		if (tag)
			tag->pool = 0;
	}
	spin_unlock_irqrestore(&cache_lock, flags);
}

static void smi_invalidate_inode(int pool, struct cleancache_filekey key)
{
	unsigned long flags;
	u32 bucket = smi_hash(pool, &key) % ARRAY_SIZE(epochs);

	/* A hash collision only discards more pages. */
	spin_lock_irqsave(&cache_lock, flags);
	if (window && !++epochs[bucket]) {
		unsigned int i;

		for (i = 0; i < slots; i++)
			tags[i].pool = 0;
	}
	spin_unlock_irqrestore(&cache_lock, flags);
}

static void smi_invalidate_fs(int pool)
{
	/* Pool IDs are never reused. Old tags cannot match a new mount. */
}

static struct cleancache_ops smi_ops = {
	.init_fs = smi_init_fs,
	.init_shared_fs = smi_init_shared,
	.put_page = smi_put,
	.get_page = smi_get,
	.invalidate_page = smi_invalidate_page,
	.invalidate_inode = smi_invalidate_inode,
	.invalidate_fs = smi_invalidate_fs,
};

/* Only the worker can start a loan. No clock or allocation in reclaim. */
static void smi_start(struct work_struct *work)
{
	void *addr;

	mutex_lock(&owner_lock);
	if (!registered || !heap_idle || suspended || window)
		goto out;
	slots = smi_size >> PAGE_SHIFT;
	tags = vzalloc(slots * sizeof(*tags));
	if (!tags)
		goto out;
	if (msm_bus_scale_client_update_request(bus_id, 1))
		goto free_tags;
	/* SMI is RAM, exclusively CPU-owned until smi_stop completes. */
	addr = (void __force *)ioremap_cached(smi_base, smi_size);
	if (!addr) {
		msm_bus_scale_client_update_request(bus_id, 0);
		goto free_tags;
	}
	spin_lock_irq(&cache_lock);
	window = addr;
	spin_unlock_irq(&cache_lock);
	goto out;
free_tags:
	vfree(tags);
	tags = NULL;
out:
	mutex_unlock(&owner_lock);
}
static DECLARE_DELAYED_WORK(start_work, smi_start);

/*
 * Called under owner_lock. Wait for in-flight copies, then scrub even
 * invalidated pages before another client can map this physical range.
 */
static void smi_stop(void)
{
	unsigned int i;
	void *addr;

	spin_lock_irq(&cache_lock);
	addr = window;
	window = NULL;
	busy = false;
	spin_unlock_irq(&cache_lock);
	if (!addr)
		return;
	cancel_delayed_work(&bandwidth_work);
	msm_bus_scale_client_update_request(bus_id, 2);
	for (i = 0; i < slots; i++) {
		void *p = addr + (i << PAGE_SHIFT);

		if (!tags[i].written)
			continue;
		memset(p, 0, PAGE_SIZE);
		dmac_flush_range(p, p + PAGE_SIZE);
		if (!(i & 63))
			cond_resched();
	}
	outer_flush_range(smi_base, smi_base + smi_size);
	/* Complete CPU writes before turning off the SMI bus. */
	mb();
	iounmap((void __iomem __force *)addr);
	msm_bus_scale_client_update_request(bus_id, 0);
	vfree(tags);
	tags = NULL;
}

void batman_smi_idle(unsigned long base, unsigned long size, bool idle)
{
	mutex_lock(&owner_lock);
	heap_idle = idle && base && size && IS_ALIGNED(base, PAGE_SIZE) &&
		    IS_ALIGNED(size, PAGE_SIZE);
	if (!heap_idle) {
		smi_stop();
	} else {
		smi_base = base;
		smi_size = size;
		if (registered && !suspended)
			schedule_delayed_work(&start_work, HZ);
	}
	mutex_unlock(&owner_lock);
}

static int smi_pm(struct notifier_block *nb, unsigned long event, void *unused)
{
	mutex_lock(&owner_lock);
	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		suspended = true;
		smi_stop();
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		suspended = false;
		if (heap_idle)
			schedule_delayed_work(&start_work, HZ);
		break;
	}
	mutex_unlock(&owner_lock);
	return NOTIFY_OK;
}

static struct notifier_block smi_nb = {
	.notifier_call = smi_pm,
};

/* Release the memory before the video firmware can restart. */
static int smi_reboot(struct notifier_block *nb, unsigned long event, void *data)
{
	mutex_lock(&owner_lock);
	registered = false;
	smi_stop();
	mutex_unlock(&owner_lock);
	return NOTIFY_DONE;
}

static struct notifier_block smi_reboot_nb = {
	.notifier_call = smi_reboot,
};

/*
 * SMI may survive a warm reset without a reboot notification. Wipe the
 * idle heap before userspace starts, even when no page is cached yet.
 */
static int __init smi_clear_heap(void)
{
	void __iomem *p;
	int ret;

	mutex_lock(&owner_lock);
	ret = -EBUSY;
	if (!heap_idle)
		goto out;
	ret = msm_bus_scale_client_update_request(bus_id, 2);
	if (ret)
		goto out;
	p = ioremap_wc(smi_base, smi_size);
	if (p) {
		memset((void __force *)p, 0, smi_size);
		/* Drain all write-combined stores before dropping the vote. */
		mb();
		iounmap(p);
	} else {
		ret = -ENOMEM;
	}
	msm_bus_scale_client_update_request(bus_id, 0);
out:
	mutex_unlock(&owner_lock);
	return ret;
}

static int __init smi_cache_init(void)
{
	int ret;

	if (cleancache_enabled || !smi_size)
		return 0;
	bus_id = (unsigned long)setup_smi_region();
	if (!bus_id || IS_ERR_VALUE(bus_id))
		return -ENODEV;
	ret = smi_clear_heap();
	if (ret)
		goto unregister_bus;
	ret = register_pm_notifier(&smi_nb);
	if (ret)
		goto unregister_bus;
	ret = register_reboot_notifier(&smi_reboot_nb);
	if (ret) {
		unregister_pm_notifier(&smi_nb);
		goto unregister_bus;
	}
	cleancache_register_ops(&smi_ops);
	mutex_lock(&owner_lock);
	registered = true;
	if (heap_idle)
		schedule_delayed_work(&start_work, HZ);
	mutex_unlock(&owner_lock);

	return 0;

unregister_bus:
	msm_bus_scale_unregister_client(bus_id);
	return ret;
}
late_initcall(smi_cache_init);
#endif
