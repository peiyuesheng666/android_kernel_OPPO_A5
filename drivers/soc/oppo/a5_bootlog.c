// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00: two protected per-boot banks in logdump's last 2 MiB.
 * All block I/O is sleepable. Panic only marks the path unavailable; existing
 * ramoops/panic handling remains responsible for atomic crash capture.
 */
#include "a5_bootguard.h"
#include <linux/completion.h>
#include <linux/hex.h>
#include <linux/of.h>
#include <linux/panic_notifier.h>
#include <linux/atomic.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/random.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>
#include "a5_bootlog_protocol.h"

#define LOG_START ((64 - 2) * 1024 * 1024ULL)
#define A5_LOG_MODE (BLK_OPEN_READ | BLK_OPEN_WRITE)
static DEFINE_MUTEX(a5_log_lock);
static DECLARE_COMPLETION(a5_archived_bank_acked);
/* IRQ-safe request only: the logger performs block I/O in its own context. */
void a5_bootlog_kick(void)
{
    complete(&a5_archived_bank_acked);
}

static atomic_t a5_panicking = ATOMIC_INIT(0);
static bool enabled, a5_final_committed;
static struct block_device *a5_bdev;
static struct file *a5_bdev_file;
static u8 *a5_image, *a5_data, *a5_head;
static struct a5p_bank a5_banks[2];
static int a5_current_bank = -1, a5_last_error = -EAGAIN;
static u64 a5_generation, a5_sequence;
static u8 a5_boot_id[16];

static int __init a5_log_enable(char *arg)
{
	enabled = !strcmp(arg, "1");
	return 1;
}
__setup("a5logpart=", a5_log_enable);

static bool a5_cannot_sleep(void)
{
	/* All real callers are process-context callbacks. This additionally
	 * rejects accidental atomic callers; it does not make atomic I/O safe.
	 */
	return atomic_read(&a5_panicking) || in_atomic() || irqs_disabled();
}

/* vmalloc buffers only; offsets are relative to the strictly checked tail.
 * Successful writes include preflush/FUA and submit_bio_wait completion.
 */
static int a5_io(bool write, u32 offset, void *buffer, u32 size)
{
	struct bio *bio;
	u32 pos;
	int ret;

	if (a5_cannot_sleep())
		return -EWOULDBLOCK;
	if (!size || offset > A5P_TAIL || size > A5P_TAIL - offset ||
	    (offset | size) & (A5P_PAGE - 1) || size > A5P_SLOT)
		return -EINVAL;
	bio = bio_alloc(a5_bdev, size / PAGE_SIZE,
		write ? REQ_OP_WRITE | REQ_SYNC | REQ_PREFLUSH | REQ_FUA :
		REQ_OP_READ | REQ_SYNC, GFP_NOIO);
	if (!bio)
		return -ENOMEM;
	bio->bi_iter.bi_sector = (LOG_START + offset) >> 9;
	for (pos = 0; pos < size; pos += PAGE_SIZE) {
		if (bio_add_page(bio, vmalloc_to_page((u8 *)buffer + pos),
				 PAGE_SIZE, 0) != PAGE_SIZE) {
			bio_put(bio);
			return -EIO;
		}
	}
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

static int a5_disk_write(void *ctx, u32 offset, const void *buffer, u32 size)
{
	return a5_io(true, offset, (void *)buffer, size);
}

static int a5_reload_locked(void)
{
	u32 off, size;
	int ret;

	for (off = 0; off < A5P_TAIL; off += size) {
		size = min_t(u32, A5P_SLOT, A5P_TAIL - off);
		ret = a5_io(false, off, a5_image + off, size);
		if (ret)
			return ret;
	}
	a5p_scan_bank(a5_image, 0, &a5_banks[0]);
	a5p_scan_bank(a5_image, 1, &a5_banks[1]);
	return 0;
}

/* Runtime lookup: early_lookup_bdev() is __init and cannot be called by
 * the periodic thread after init memory has been freed.
 */
static int a5_match_partition(struct device *dev, const void *label)
{
	struct block_device *bdev = dev_to_bdev(dev);

	return bdev->bd_meta_info &&
		!strcmp(bdev->bd_meta_info->volname, label) &&
		!strcmp(bdev->bd_disk->disk_name, "mmcblk0");
}

static int a5_ready_locked(void)
{
	struct block_device *bdev;
	struct device *partition;
	struct file *bdev_file;
	dev_t dev;
	int ret;

	if (a5_bdev)
		return 0;
	if (!a5_image) {
		a5_image = vzalloc(A5P_TAIL);
		a5_data = vzalloc(A5P_DATA);
		a5_head = vzalloc(A5P_PAGE);
		if (!a5_image || !a5_data || !a5_head) {
			vfree(a5_image);
			vfree(a5_data);
			vfree(a5_head);
			a5_image = a5_data = a5_head = NULL;
			return -ENOMEM;
		}
	}
	partition = class_find_device(&block_class, NULL, "logdump", a5_match_partition);
	if (!partition)
		return -ENODEV;
	dev = partition->devt;
	put_device(partition);
	bdev_file = bdev_file_open_by_dev(dev, A5_LOG_MODE, &a5_bdev, NULL);
	if (IS_ERR(bdev_file))
		return PTR_ERR(bdev_file);
	bdev = file_bdev(bdev_file);
	/* Refuse another device, partition extent, block size or page geometry. */
	if (!bdev_is_partition(bdev) ||
	    strcmp(bdev->bd_disk->disk_name, "mmcblk0") ||
	    get_start_sect(bdev) != 1672208 ||
	    bdev_nr_sectors(bdev) != 131072 ||
	    bdev_logical_block_size(bdev) > A5P_PAGE) {
		bdev_fput(bdev_file);
		return -EINVAL;
	}
	a5_bdev = bdev;
	a5_bdev_file = bdev_file;
	ret = a5_reload_locked();
	if (ret) {
		a5_bdev = NULL;
		a5_bdev_file = NULL;
		bdev_fput(bdev_file);
		return ret;
	}
	pr_notice("A5LOGPART v2: protected tail banks ready\n");
	return 0;
}

static int a5_snapshot_locked(enum a5p_reason reason)
{
	struct kmsg_dump_iter dump;
	struct a5p_bank *b;
	size_t len = 0;
	u64 max;
	u32 off, aligned;
	unsigned int slot;
	int ret;

	if (a5_final_committed)
		return 0;
	ret = a5_ready_locked();
	if (ret)
		return ret;
	/* Always rescan stable media after an I/O error, never trust stale RAM. */
	if (a5_last_error && a5_last_error != -ENOSPC && a5_last_error != -EUCLEAN) {
		ret = a5_reload_locked();
		if (ret)
			return ret;
		if (a5_current_bank >= 0) {
			b = &a5_banks[a5_current_bank];
			if (b->valid && b->generation == a5_generation &&
			    !memcmp(b->boot_id, a5_boot_id, 16)) {
				/* A failed completion can still have left a valid header. */
				a5_sequence = max(a5_sequence, b->sequence);
			} else if (!a5_sequence) {
				/* No current-boot record ever committed. Permit exact ACK
				 * of surviving legacy evidence after an interrupted migration.
				 */
				a5_current_bank = -1;
			}
		}
	}
	if (a5_current_bank < 0) {
		ret = a5p_pick_bank(a5_banks);
		if (ret < 0)
			return ret;
		max = a5p_max_generation(a5_image, a5_banks);
		if (max == U64_MAX)
			return -EOVERFLOW;
		a5_current_bank = ret;
		a5_generation = max + 1;
	}
	b = &a5_banks[a5_current_bank];
	/* An unacknowledged earlier boot must never be reached by this writer. */
	if (b->corrupt || (b->valid &&
	    (b->generation != a5_generation || memcmp(b->boot_id, a5_boot_id, 16)) &&
	    !b->acked))
		return -EUCLEAN;
	if (a5_sequence == U64_MAX)
		return -EOVERFLOW;
	slot = b->valid && !b->legacy ? b->slot ^ 1 : 0;
	memset(a5_data, 0, A5P_DATA);
	kmsg_dump_rewind(&dump);
	if (!kmsg_dump_get_buffer(&dump, true, a5_data, A5P_DATA, &len) || !len)
		return -ENODATA;
	a5p_make_record(a5_head, a5_data, len, a5_generation, a5_boot_id,
			 a5_sequence + 1, ktime_get_boottime_ns(), reason);
	ret = a5p_publish(a5_disk_write, NULL, a5_current_bank, slot, a5_head, a5_data);
	if (ret)
		return ret;
	/* Mirror only confirmed stable writes. Failed writes force a disk rescan. */
	off = a5p_slot_offset(a5_current_bank, slot);
	aligned = ALIGN(len, A5P_PAGE);
	memcpy(a5_image + off + A5P_PAGE, a5_data, aligned);
	memcpy(a5_image + off, a5_head, A5P_PAGE);
	a5p_scan_bank(a5_image, a5_current_bank, b);
	if (!b->valid || b->generation != a5_generation ||
	    memcmp(b->boot_id, a5_boot_id, 16) || b->sequence != a5_sequence + 1)
		return -EIO;
	a5_sequence++;
	if (reason != A5P_PERIODIC)
		a5_final_committed = true;
	return 0;
}

static int a5_snapshot(enum a5p_reason reason)
{
	int ret;

	if (!enabled)
		return -ENODEV;
	if (a5_cannot_sleep())
		return -EWOULDBLOCK;
	mutex_lock(&a5_log_lock);
	ret = a5_snapshot_locked(reason);
	a5_last_error = ret;
	mutex_unlock(&a5_log_lock);
	return ret;
}

int a5_bootlog_commit(void)
{
	int ret = a5_snapshot(A5P_BOOT_FAILURE);

	pr_notice("A5LOGPART: final failure commit status=%d\n", ret);
	return ret;
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned int i;
	int len, ret;

	if (a5_cannot_sleep())
		return -EWOULDBLOCK;
	mutex_lock(&a5_log_lock);
	ret = a5_ready_locked();
	if (!ret)
		ret = a5_reload_locked();
	len = scnprintf(buf, PAGE_SIZE,
		"version=2 ready=%u current_bank=%d current_generation=%llu current_boot_id=%*phN current_sequence=%llu final=%u last_error=%d init_error=%d\n",
		!!a5_bdev, a5_current_bank, a5_generation, 16, a5_boot_id,
		a5_sequence, a5_final_committed, a5_last_error, ret);
	if (!ret) {
		for (i = 0; i < 2; i++) {
			const struct a5p_bank *b = &a5_banks[i];

			len += scnprintf(buf + len, PAGE_SIZE - len,
				"bank=%u state=%s legacy=%u valid_mask=%x generation=%llu boot_id=%*phN sequence=%llu snapshot_crc=%08x evidence_crc=%08x reason=%u\n",
				i, b->corrupt ? "corrupt" : !b->valid ? "empty" :
				b->acked ? "acked" : "protected", b->legacy, b->valid_mask,
				b->generation, 16, b->boot_id, b->sequence,
				b->snapshot_crc, b->evidence_crc, b->reason);
		}
	}
	mutex_unlock(&a5_log_lock);
	return len;
}

/* Host must first archive and validate the complete evidence. A token carries
 * exact bank/boot/snapshot/bank-CRC identity; no wildcard or automatic ACK.
 */
static ssize_t ack_store(struct kobject *kobj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	struct a5p_bank token = { .valid = true };
	unsigned long long generation, sequence;
	u32 snapshot_crc, evidence_crc, off;
	unsigned int bank;
	char id[33], extra;
	int ret;

	if (sscanf(buf, "%u %llu %32s %llu %x %x %c", &bank, &generation,
		   id, &sequence, &snapshot_crc, &evidence_crc, &extra) != 6 ||
	    bank > 1 || strlen(id) != 32 || hex2bin(token.boot_id, id, 16))
		return -EINVAL;
	token.generation = generation;
	token.sequence = sequence;
	token.snapshot_crc = snapshot_crc;
	token.evidence_crc = evidence_crc;
	if (a5_cannot_sleep())
		return -EWOULDBLOCK;
	mutex_lock(&a5_log_lock);
	ret = a5_ready_locked();
	if (ret)
		goto out;
	ret = a5_reload_locked();
	if (ret)
		goto out;
	/* Current-bank ACKs could race periodic/final snapshots: always reject. */
	ret = a5p_authorize_ack(bank, a5_current_bank, &a5_banks[bank], &token);
	if (ret)
		goto out;
	a5p_make_ack(a5_head, bank, &token);
	ret = a5p_publish_ack(a5_disk_write, NULL, bank, a5_head);
	if (ret)
		goto out;
	off = A5P_ACK_BASE + bank * 2 * A5P_PAGE;
	memcpy(a5_image + off, a5_head, A5P_PAGE);
	memcpy(a5_image + off + A5P_PAGE, a5_head, A5P_PAGE);
	a5p_scan_bank(a5_image, bank, &a5_banks[bank]);
	if (!a5_banks[bank].acked)
		ret = -EIO;
out:
	if (ret)
		a5_last_error = ret;
	pr_notice("A5LOGPART: explicit ACK bank=%u generation=%llu status=%d\n",
		  bank, generation, ret);
	mutex_unlock(&a5_log_lock);
	if (!ret)
		complete(&a5_archived_bank_acked);
	return ret ? ret : count;
}

static struct kobj_attribute status_attr = __ATTR_RO(status);
static struct kobj_attribute ack_attr = __ATTR(ack, 0200, NULL, ack_store);

static int a5_panic_mark(struct notifier_block *nb, unsigned long event, void *data)
{
	atomic_set(&a5_panicking, 1);
	return NOTIFY_DONE;
}

static struct notifier_block a5_panic_nb = {
	.notifier_call = a5_panic_mark,
	.priority = INT_MAX,
};

static int a5_reboot_commit(struct notifier_block *nb, unsigned long event, void *data)
{
	int ret = a5_snapshot(event == SYS_RESTART ? A5P_RESTART : A5P_SHUTDOWN);

	if (ret)
		pr_emerg("A5LOGPART: reboot final NOT saved, status=%d; prior evidence retained\n", ret);
	else
		pr_notice("A5LOGPART: reboot final durably committed\n");
	return NOTIFY_DONE;
}

static struct notifier_block a5_reboot_nb = {
	.notifier_call = a5_reboot_commit,
	.priority = INT_MAX,
};

static int a5_log_thread(void *unused)
{
	unsigned int attempt, periodic_round = 1;
	int ret;

	for (attempt = 0; attempt < 600; attempt++) {
		if (kthread_should_stop() || READ_ONCE(a5_final_committed) ||
		    atomic_read(&a5_panicking))
			goto stopped;
		ret = a5_snapshot(A5P_PERIODIC);
		if (ret != -ENODEV && ret != -EBUSY)
			break;
		msleep(50);
	}
	/* Runtime failures are not limited to the first minutes after boot.
	 * Keep the existing fast/steady intervals, but saturate the warm-up
	 * counter instead of ending the writer (or eventually wrapping it).
	 */
	while (!kthread_should_stop() && !READ_ONCE(a5_final_committed) &&
	       !atomic_read(&a5_panicking)) {
		ret = a5_snapshot(A5P_PERIODIC);
		if (ret)
			pr_err_ratelimited("A5LOGPART: snapshot unavailable status=%d (protected evidence is never overwritten)\n", ret);
		wait_for_completion_timeout(&a5_archived_bank_acked,
			msecs_to_jiffies(periodic_round < 120 && !ret ? 250 : 5000));
		if (periodic_round < 120)
			periodic_round++;
	}
stopped:
	pr_notice("A5LOGPART: periodic logger stopped final=%u panic=%d stop=%d; reboot commit remains armed\n",
		  READ_ONCE(a5_final_committed), atomic_read(&a5_panicking),
		  kthread_should_stop());
	return 0;
}

static int __init a5_log_init(void)
{
	struct kobject *kobj;
	struct task_struct *task;
	int ret;

	if (!enabled || !a5_diagnostics_present())
		return 0;
	BUILD_BUG_ON(PAGE_SIZE != A5P_PAGE);
	BUILD_BUG_ON(sizeof(struct a5p_record) != 80);
	BUILD_BUG_ON(sizeof(struct a5p_v1) != 40);
	do {
		get_random_bytes(a5_boot_id, sizeof(a5_boot_id));
	} while (a5p_zero(a5_boot_id, sizeof(a5_boot_id)));
	kobj = kobject_create_and_add("a5_bootlog", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_file(kobj, &status_attr.attr);
	if (ret)
		goto put;
	ret = sysfs_create_file(kobj, &ack_attr.attr);
	if (ret)
		goto status;
	ret = atomic_notifier_chain_register(&panic_notifier_list, &a5_panic_nb);
	if (ret)
		goto ack;
	ret = register_reboot_notifier(&a5_reboot_nb);
	if (ret)
		goto panic;
	task = kthread_run(a5_log_thread, NULL, "a5-bootlog");
	if (!IS_ERR(task))
		return 0;
	ret = PTR_ERR(task);
	unregister_reboot_notifier(&a5_reboot_nb);
panic:
	atomic_notifier_chain_unregister(&panic_notifier_list, &a5_panic_nb);
ack:
	sysfs_remove_file(kobj, &ack_attr.attr);
status:
	sysfs_remove_file(kobj, &status_attr.attr);
put:
	kobject_put(kobj);
	return ret;
}
subsys_initcall(a5_log_init);
