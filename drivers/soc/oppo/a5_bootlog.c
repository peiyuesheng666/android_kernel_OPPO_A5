// SPDX-License-Identifier: GPL-2.0-only
/* Experimental PBAM00 printk snapshots, last 2 MiB of logdump only.
 * Process-context I/O: this is not an atomic/panic block writer.
 */
#include <linux/a5_bootguard.h>
#include <linux/mutex.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/genhd.h>
#include <linux/init.h>
#include <linux/kmsg_dump.h>
#include <linux/mount.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#define LOG_START ((64 - 2) * 1024 * 1024ULL)
#define SLOT_SIZE (512 * 1024)
#define DATA_SIZE (SLOT_SIZE - PAGE_SIZE)
static DEFINE_MUTEX(a5_log_commit_lock);
static unsigned int a5_log_sequence;
static bool a5_log_final_committed;
static bool enabled;
static int __init a5_log_enable(char *arg)
{
 enabled = !strcmp(arg, "1");
 return 1;
}
__setup("a5logpart=", a5_log_enable);

struct a5_log_header {
 char magic[16];
 __le32 version;
 __le32 length;
 __le32 crc;
 __le32 sequence;
 __le64 uptime_ns;
};

static int a5_write(struct block_device *bdev, void *buffer,
                    size_t size, loff_t offset)
{
 struct bio *bio;
 size_t pos;
 int ret;
 bio = bio_alloc(GFP_NOIO, size / PAGE_SIZE);
 if (!bio)
  return -ENOMEM;
 bio_set_dev(bio, bdev);
 bio->bi_iter.bi_sector = offset >> 9;
 bio_set_op_attrs(bio, REQ_OP_WRITE, REQ_SYNC | REQ_PREFLUSH | REQ_FUA);
 for (pos = 0; pos < size; pos += PAGE_SIZE) {
  if (bio_add_page(bio, vmalloc_to_page(buffer + pos), PAGE_SIZE, 0)
      != PAGE_SIZE) {
   bio_put(bio);
   return -EIO;
  }
 }
 ret = submit_bio_wait(bio);
 bio_put(bio);
 return ret;
}

static int a5_log_thread(void *unused)
{
 struct block_device *bdev = NULL;
 struct a5_log_header *header;
 struct kmsg_dumper dump = { .active = true };
 void *data, *head;
 dev_t dev;
 size_t len;
 int attempt, ret = 0;
 unsigned int seq;
 loff_t off;
 data = vzalloc(DATA_SIZE);
 head = vzalloc(PAGE_SIZE);
 if (!data || !head) {
  ret = -ENOMEM;
  goto out;
 }
 /* Start before device initcalls; wait without blocking driver probing. */
 for (attempt = 0; attempt < 600; attempt++) {
  dev = name_to_dev_t("PARTLABEL=logdump");
  if (dev) {
   bdev = blkdev_get_by_dev(dev, FMODE_WRITE | FMODE_EXCL,
                            a5_log_thread);
   if (!IS_ERR(bdev))
    break;
   bdev = NULL;
  }
  msleep(50);
 }
 if (!bdev) {
  ret = -ENODEV;
  goto out;
 }
 /* Refuse any different disk, GPT extent or partition size. */
 if (!bdev->bd_part || strcmp(bdev->bd_disk->disk_name, "mmcblk0") ||
     bdev->bd_part->start_sect != 1672208 ||
     part_nr_sects_read(bdev->bd_part) != 131072) {
  ret = -EINVAL;
  goto out;
 }
 pr_notice("A5LOGPART v1: logdump tail recorder ready\n");
 for (seq = 1; seq <= 246; seq++) {
  memset(data, 0, DATA_SIZE);
  kmsg_dump_rewind(&dump);
  len = 0;
  kmsg_dump_get_buffer(&dump, true, data, DATA_SIZE, &len);
  /* Preserve the first snapshot; keep the latest past the 600s bootguard. */
  off = LOG_START + (seq == 1 ? 0 : SLOT_SIZE);
  mutex_lock(&a5_log_commit_lock);
  if (a5_log_final_committed) {
   mutex_unlock(&a5_log_commit_lock);
   break;
  }
  ret = a5_write(bdev, data, ALIGN(len, PAGE_SIZE), off + PAGE_SIZE);
  if (ret) {
   mutex_unlock(&a5_log_commit_lock);
   break;
  }
  memset(head, 0, PAGE_SIZE);
  header = head;
  memcpy(header->magic, "A5LOGPART-v1", 12);
  header->version = cpu_to_le32(1);
  header->length = cpu_to_le32(len);
  header->crc = cpu_to_le32(crc32_le(~0, data, len) ^ ~0);
  header->sequence = cpu_to_le32(++a5_log_sequence);
  header->uptime_ns = cpu_to_le64(ktime_get_boottime_ns());
  ret = a5_write(bdev, head, PAGE_SIZE, off);
  mutex_unlock(&a5_log_commit_lock);
  if (ret)
   break;
  /* Dense early records, then bounded I/O every 5s until about 11min. */
  msleep(seq < 120 ? 250 : 5000);
 }
out:
 if (bdev)
  blkdev_put(bdev, FMODE_WRITE | FMODE_EXCL);
 vfree(data);
 vfree(head);
 pr_notice("A5LOGPART: recorder exited, status=%d\n", ret);
 return ret;
}

/* Sleepable bootguard path only: never call from panic/atomic context.
 * Return success only after payload and header writes complete with flush/FUA.
 * The original first snapshot is preserved; the final snapshot uses slot 2.
 */
int a5_bootlog_commit(void)
{
 struct block_device *bdev;
 struct a5_log_header *header;
 struct kmsg_dumper dump = { .active = true };
 void *data, *head;
 dev_t dev;
 size_t len = 0;
 int ret;

 if (!enabled)
  return -ENODEV;
 data = vzalloc(DATA_SIZE);
 head = vzalloc(PAGE_SIZE);
 if (!data || !head) {
  ret = -ENOMEM;
  goto free;
 }
 dev = name_to_dev_t("PARTLABEL=logdump");
 if (!dev) {
  ret = -ENODEV;
  goto free;
 }
 /* Same exclusive holder as the periodic recorder; no other partition. */
 bdev = blkdev_get_by_dev(dev, FMODE_WRITE | FMODE_EXCL,
                         a5_log_thread);
 if (IS_ERR(bdev)) {
  ret = PTR_ERR(bdev);
  goto free;
 }
 if (!bdev->bd_part || strcmp(bdev->bd_disk->disk_name, "mmcblk0") ||
     bdev->bd_part->start_sect != 1672208 ||
     part_nr_sects_read(bdev->bd_part) != 131072) {
  ret = -EINVAL;
  goto close;
 }
 mutex_lock(&a5_log_commit_lock);
 pr_notice("A5LOGPART: committing final failure snapshot before restart\n");
 kmsg_dump_rewind(&dump);
 if (!kmsg_dump_get_buffer(&dump, true, data, DATA_SIZE, &len) || !len) {
  ret = -ENODATA;
  goto unlock;
 }
 ret = a5_write(bdev, data, ALIGN(len, PAGE_SIZE),
                LOG_START + SLOT_SIZE + PAGE_SIZE);
 if (ret)
  goto unlock;
 header = head;
 memcpy(header->magic, "A5LOGPART-v1", 12);
 header->version = cpu_to_le32(1);
 header->length = cpu_to_le32(len);
 header->crc = cpu_to_le32(crc32_le(~0, data, len) ^ ~0);
 header->sequence = cpu_to_le32(++a5_log_sequence);
 header->uptime_ns = cpu_to_le64(ktime_get_boottime_ns());
 ret = a5_write(bdev, head, PAGE_SIZE, LOG_START + SLOT_SIZE);
 if (!ret)
  a5_log_final_committed = true;
unlock:
 mutex_unlock(&a5_log_commit_lock);
close:
 blkdev_put(bdev, FMODE_WRITE | FMODE_EXCL);
free:
 vfree(data);
 vfree(head);
 pr_notice("A5LOGPART: final commit status=%d\n", ret);
 return ret;
}

static int __init a5_log_init(void)
{
 struct task_struct *task;
 if (!enabled)
  return 0;
 pr_notice("A5LOGPART v1: recorder starting\n");
 task = kthread_run(a5_log_thread, NULL, "a5-bootlog");
 return PTR_ERR_OR_ZERO(task);
}
subsys_initcall(a5_log_init);
