// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 bring-up. PID 1 supplies a loop device backed by a fresh cache file.
 * Each slot is committed once, data before header. No raw partition is accepted.
 */
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/completion.h>
#include "a5_bootguard.h"
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kmsg_dump.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/major.h>
#include <linux/of.h>
#include <linux/pid.h>
#include <linux/sizes.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>

#define SLOT_BYTES (512 * 1024U)
#define HEADER_BYTES 4096U
#define MEDIA_BYTES (16 * SLOT_BYTES)
/* The last 4 KiB of the file belong to the actual deadline event. */
static DECLARE_COMPLETION(deadline_event);
static DECLARE_COMPLETION(deadline_saved);
static unsigned int expired_seconds;
static u64 expired_at_ns;
static bool enabled;
static atomic_t started = ATOMIC_INIT(0);
static int __init enable_trace(char *arg)
{
	enabled = !strcmp(arg, "1");
	return 1;
}
__setup("a5cachetrace=", enable_trace);

static int trace_write(struct block_device *dev, u32 offset, void *buf, size_t size)
{
	while (size) {
		struct bio *bio;
		size_t chunk = min_t(size_t, size, SZ_64K);
		int ret;

		bio = bio_alloc(dev, DIV_ROUND_UP(chunk, PAGE_SIZE), REQ_OP_WRITE |
				REQ_SYNC | REQ_PREFLUSH | REQ_FUA, GFP_NOIO);
		if (!bio)
			return -ENOMEM;
		bio->bi_iter.bi_sector = offset >> SECTOR_SHIFT;
		for (size_t p = 0; p < chunk; p += PAGE_SIZE) {
			size_t n = min_t(size_t, PAGE_SIZE, chunk - p);
			if (bio_add_page(bio, vmalloc_to_page(buf + p), n, 0) != n) {
				bio_put(bio);
				return -EIO;
			}
		}
		ret = submit_bio_wait(bio);
		bio_put(bio);
		if (ret)
			return ret;
		size -= chunk;
		buf += chunk;
		offset += chunk;
	}
	return 0;
}

void a5_cache_trace_deadline(unsigned int seconds)
{
	if (!atomic_read(&started))
		return;
	expired_seconds = seconds;
	expired_at_ns = ktime_get_boottime_ns();
	complete(&deadline_event);
	/* Preserve the warm reset even when the storage thread is stuck. */
	wait_for_completion_timeout(&deadline_saved, msecs_to_jiffies(200));
}

static int trace_main(void *arg)
{
	static const u16 at[] = {0,1,2,4,7,12,20,32,48,70,100,130,160,200,240,265};
	struct file *file = arg;
	struct block_device *dev = file_bdev(file);
	char *slot = vzalloc(SLOT_BYTES);
	u64 start = ktime_get_boottime_seconds();
	unsigned int i;

	if (!slot)
		goto out;
	for (i = 0; i < ARRAY_SIZE(at); ++i) {
		struct kmsg_dump_iter iter;
		char *payload = slot + HEADER_BYTES;
		size_t len = 0;
		u32 offset = i * SLOT_BYTES;
		int ret;

		size_t capacity = SLOT_BYTES - HEADER_BYTES;

		if (i == ARRAY_SIZE(at) - 1)
			capacity -= HEADER_BYTES;
		while (ktime_get_boottime_seconds() < start + at[i]) {
			if (wait_for_completion_timeout(&deadline_event, msecs_to_jiffies(200)))
				goto record_expiry;
		}
		kmsg_dump_rewind(&iter);
		if (!kmsg_dump_get_buffer(&iter, true, payload, capacity, &len) || !len)
			continue;
		memset(payload+len, 0, ALIGN(len, HEADER_BYTES)-len);
		ret = trace_write(dev, offset + HEADER_BYTES, payload, ALIGN(len, HEADER_BYTES));
		if (!ret) {
			memset(slot, 0, HEADER_BYTES);
			scnprintf(slot, HEADER_BYTES, "A5CACHE1 %u %llu %zu %08x\n", i,
				  ktime_get_boottime_seconds(), len, crc32_le(~0, payload, len) ^ ~0);
			ret = trace_write(dev, offset, slot, HEADER_BYTES);
		}
		if (ret) {
			pr_err("A5CACHE: snapshot %u failed: %d\n", i, ret);
			break;
		}
	}
	while (a5_bootguard_is_armed() && ktime_get_boottime_seconds() <= 601) {
		if (wait_for_completion_timeout(&deadline_event, HZ))
			goto record_expiry;
	}
	goto free_slot;
record_expiry:
	{
		int len;

		memset(slot, 0, HEADER_BYTES);
		len = scnprintf(slot, HEADER_BYTES, "A5EXPIRE1 %u %llu", expired_seconds, expired_at_ns);
		scnprintf(slot + len, HEADER_BYTES - len, " %08x\n", crc32_le(~0, slot, len) ^ ~0);
		if (!trace_write(dev, MEDIA_BYTES - HEADER_BYTES, slot, HEADER_BYTES))
			complete(&deadline_saved);
	}
free_slot:
	vfree(slot);
out:
	fput(file);
	return 0;
}

static ssize_t loop_fd_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	struct task_struct *task;
	struct block_device *dev;
	struct file *file;
	unsigned int fd;
	int ret;

	if (!is_global_init(current) || kstrtouint(buf, 10, &fd))
		return -EPERM;
	file = fget(fd);
	if (!file)
		return -EBADF;
	if (!S_ISBLK(file_inode(file)->i_mode) || !(file->f_mode & FMODE_WRITE))
		goto invalid;
	dev = file_bdev(file);
	if (!dev || MAJOR(dev->bd_dev) != LOOP_MAJOR || bdev_is_partition(dev) ||
	    bdev_nr_bytes(dev) != MEDIA_BYTES || PAGE_SIZE != HEADER_BYTES)
		goto invalid;
	if (atomic_cmpxchg(&started, 0, 1)) {
		fput(file);
		return -EBUSY;
	}
	task = kthread_run(trace_main, file, "a5-cache-trace");
	if (!IS_ERR(task))
		return count;
	atomic_set(&started, 0);
	ret = PTR_ERR(task);
	fput(file);
	return ret;
invalid:
	fput(file);
	return -EINVAL;
}
static struct kobj_attribute fd_attr = __ATTR_WO(loop_fd);
static int __init a5_cache_trace_init(void)
{
	struct kobject *kobj;
	int ret;

	struct device_node *node;

	if (!enabled)
		return 0;
	node = of_find_compatible_node(NULL, NULL, "oppo,pbam00-bootguard");
	if (!node)
		return 0;
	of_node_put(node);
	kobj = kobject_create_and_add("a5_cache_trace", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_file(kobj, &fd_attr.attr);
	if (ret)
		kobject_put(kobj);
	return ret;
}
late_initcall(a5_cache_trace_init);
