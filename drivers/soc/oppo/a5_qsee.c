// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 vendor QSEECom version and application discovery ABI. */
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>
#include "a5_keymaster.h"

struct a5_app_query {
	char name[64];
	__u32 id, arch;
};

/* These mirror the distinct arm64 and compat SET_MEM ioctl layouts. */
struct a5_mem64 { __s32 fd; __u32 pad; __u64 base; __u32 len, tail; };
struct a5_mem32 { __s32 fd; __u32 base, len; };

struct a5_shared {
	struct dma_buf *buf;
	struct dma_buf_attachment *attachment;
	struct sg_table *sgt;
	unsigned long user_base;
	u32 len;
};

struct a5_session {
	struct device *dev;
	struct mutex lock;
	struct a5_shared mem;
	u32 keymaster_id;
};

/* Read-only after probe. The firmware can address only this nonsecure pool. */
static phys_addr_t shm_start, shm_end;

static void a5_shared_put(struct a5_shared *m)
{
	if (m->sgt)
		dma_buf_unmap_attachment_unlocked(m->attachment, m->sgt, DMA_BIDIRECTIONAL);
	if (m->attachment)
		dma_buf_detach(m->buf, m->attachment);
	if (m->buf)
		dma_buf_put(m->buf);
}

static bool a5_mapping_matches(struct dma_buf *buf, unsigned long base, u32 len)
{
	struct vm_area_struct *vma;
	bool valid;

	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, base);
	valid = vma && vma->vm_file == buf->file && vma->vm_start == base &&
		vma->vm_pgoff == 0 && len <= vma->vm_end - base &&
		(vma->vm_flags & (VM_SHARED | VM_WRITE)) == (VM_SHARED | VM_WRITE);
	mmap_read_unlock(current->mm);
	return valid;
}

static int a5_shared_get(struct a5_session *s, int fd, unsigned long base,
			 u32 len, struct a5_shared *out)
{
	struct dma_buf_attachment *attachment;
	struct dma_buf *buf;
	struct sg_table *sgt;
	phys_addr_t phys;
	int ret;

	if (!len || !base || !access_ok((void __user *)base, len))
		return -EINVAL;
	buf = dma_buf_get(fd);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (len > buf->size || !buf->exp_name || strcmp(buf->exp_name, "a5-qsee-shm") ||
	    !a5_mapping_matches(buf, base, len)) {
		ret = -EINVAL;
		goto put;
	}
	attachment = dma_buf_attach(buf, s->dev);
	if (IS_ERR(attachment)) {
		ret = PTR_ERR(attachment);
		goto put;
	}
	sgt = dma_buf_map_attachment_unlocked(attachment, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto detach;
	}
	phys = sg_phys(sgt->sgl);
	if (sgt->orig_nents != 1 || sgt->nents != 1 || sg_dma_address(sgt->sgl) != phys ||
	    len > sg_dma_len(sgt->sgl) || phys < shm_start || phys >= shm_end ||
	    len > shm_end - phys) {
		ret = -ERANGE;
		goto unmap;
	}
	*out = (struct a5_shared){ .buf = buf, .attachment = attachment, .sgt = sgt,
		.user_base = base, .len = len };
	return 0;
unmap:
	dma_buf_unmap_attachment_unlocked(attachment, sgt, DMA_BIDIRECTIONAL);
detach:
	dma_buf_detach(buf, attachment);
put:
	dma_buf_put(buf);
	return ret;
}

static long a5_set_mem(struct a5_session *s, unsigned int cmd, void __user *arg)
{
	struct a5_shared next;
	struct a5_mem64 req;
	struct a5_mem32 small;
	int ret;

	if (cmd == _IOWR(0x97, 8, struct a5_mem32)) {
		if (copy_from_user(&small, arg, sizeof(small)))
			return -EFAULT;
		req.fd = small.fd;
		req.base = small.base;
		req.len = small.len;
	} else if (copy_from_user(&req, arg, sizeof(req))) {
		return -EFAULT;
	}
	ret = a5_shared_get(s, req.fd, req.base, req.len, &next);
	if (ret)
		return ret;
	a5_shared_put(&s->mem);
	s->mem = next;
	return 0;
}

static int a5_qsee_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct a5_session *s = kzalloc_obj(*s);

	if (!s)
		return -ENOMEM;
	mutex_init(&s->lock);
	s->dev = get_device(misc->parent);
	file->private_data = s;
	return nonseekable_open(inode, file);
}

static int a5_qsee_release(struct inode *inode, struct file *file)
{
	struct a5_session *s = file->private_data;

	a5_shared_put(&s->mem);
	put_device(s->dev);
	kfree(s);
	return 0;
}

static long a5_qsee_query(struct a5_session *s, void __user *arg)
{
	struct a5_app_query query;
	int ret;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;
	if (!query.name[0] || !memchr(query.name, '\0', sizeof(query.name)))
		return -EINVAL;
	s->keymaster_id = 0;
	ret = qcom_scm_qseecom_app_get_id(query.name, &query.id);
	/* A.35 interprets zero as absent and EEXIST with output as loaded. */
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;
	query.arch = 0; /* A preloaded application's ELF class is unknown. */
	if (copy_to_user(arg, &query, sizeof(query)))
		return -EFAULT;
	if (!strcmp(query.name, "keymaster64") || !strcmp(query.name, "keymaster"))
		s->keymaster_id = query.id;
	return -EEXIST;
}

struct a5_send64 { __u64 req; __u32 req_len, pad; __u64 rsp; __u32 rsp_len, tail; };
struct a5_send32 { __u32 req, req_len, rsp, rsp_len; };

static long a5_km_send(struct a5_session *s, unsigned int cmd, void __user *arg)
{
	static const __le32 set_version[] = {
		cpu_to_le32(A5_KM_SET_VERSION), cpu_to_le32(3), cpu_to_le32(1),
		cpu_to_le32(3), cpu_to_le32(1), 0,
	};
	struct a5_km_version_reply reply;
	struct a5_send64 msg;
	struct a5_send32 small;
	__le32 req[9];
	size_t reply_len;
	u32 command;
	int ret;

	if (!s->keymaster_id || !s->mem.buf)
		return -ENODEV;
	if (cmd == _IOWR(0x97, 3, struct a5_send32)) {
		if (copy_from_user(&small, arg, sizeof(small)))
			return -EFAULT;
		msg.req = small.req;
		msg.rsp = small.rsp;
		msg.req_len = small.req_len;
		msg.rsp_len = small.rsp_len;
	} else if (copy_from_user(&msg, arg, sizeof(msg))) {
		return -EFAULT;
	}
	if (msg.req != s->mem.user_base || msg.req_len > s->mem.len ||
	    msg.rsp < msg.req || msg.rsp - msg.req != msg.req_len ||
	    msg.rsp_len > s->mem.len - msg.req_len)
		return -EINVAL;
	/* A.35 may register additional space after the version exchange. */
	if ((msg.req_len != sizeof(req[0]) && msg.req_len != sizeof(set_version) &&
	     msg.req_len != sizeof(req)) ||
	    msg.rsp_len != A5_KM_VERSION_FRAME_SIZE - msg.req_len) {
		pr_info_ratelimited("PBAM00 Keymaster: unsupported version frame (mem %u, req %u, rsp %u)\n",
				    s->mem.len, msg.req_len, msg.rsp_len);
		return -EOPNOTSUPP;
	}
	if (!a5_mapping_matches(s->mem.buf, s->mem.user_base, s->mem.len) ||
	    copy_from_user(req, u64_to_user_ptr(msg.req), msg.req_len))
		return -EFAULT;
	command = le32_to_cpu(req[0]);
	switch (command) {
	case A5_KM_GET_VERSION:
		if (msg.req_len != sizeof(req[0]))
			return -EINVAL;
		reply_len = sizeof(reply);
		break;
	case A5_KM_SET_VERSION:
		if (msg.req_len != sizeof(set_version) ||
		    memcmp(req, set_version, sizeof(set_version)))
			return -EINVAL;
		reply_len = sizeof(reply.status);
		break;
	case A5_KM_CONFIGURE:
		/* A.35 serializes two 12-byte UINT records after its header.
		 * OS version and patch level come from the actual vendor request.
		 * No pointers or external buffers are allowed in this exchange.
		 */
		if (msg.req_len != sizeof(req) || req[1] != cpu_to_le32(12) ||
		    req[2] != cpu_to_le32(2) || req[3] != cpu_to_le32(0x300002c1) ||
		    req[6] != cpu_to_le32(0x300002c2))
			return -EINVAL;
		reply_len = sizeof(reply.status);
		break;
	default:
		pr_info_ratelimited("PBAM00 Keymaster: unsupported command %#x (%u bytes)\n",
				    command, msg.req_len);
		return -EOPNOTSUPP;
	}
	memset(&reply, 0, sizeof(reply));
	ret = a5_scm_keymaster_exchange(s->keymaster_id, req, msg.req_len, &reply, reply_len);
	if (ret) {
		pr_info_ratelimited("PBAM00 Keymaster: command %#x transport returned %d\n",
				    command, ret);
		return ret;
	}
	pr_notice_ratelimited("PBAM00 Keymaster: command %#x firmware status %d\n",
			     command, (s32)le32_to_cpu(reply.status));
	if (command == A5_KM_GET_VERSION && !reply.status)
		pr_notice_ratelimited("PBAM00 Keymaster: API %u.%u TA %u.%u\n",
			le32_to_cpu(reply.api_major), le32_to_cpu(reply.api_minor),
			le32_to_cpu(reply.ta_major), le32_to_cpu(reply.ta_minor));
	return copy_to_user(u64_to_user_ptr(msg.rsp), &reply, reply_len) ? -EFAULT : 0;
}

static long a5_qsee_ioctl(struct file *file, unsigned int cmd, unsigned long addr)
{
	struct a5_session *s = file->private_data;
	void __user *arg = (void __user *)addr;

	guard(mutex)(&s->lock);

	switch (cmd) {
	case _IOWR(0x97, 8, struct a5_mem64):
	case _IOWR(0x97, 8, struct a5_mem32):
		return a5_set_mem(s, cmd, arg);
	case _IOWR(0x97, 10, __u32):
		/* QSEOS 1.4 ABI selector, distinct from the SCM feature version. */
		return put_user(0x14, (__u32 __user *)arg);
	case _IOWR(0x97, 15, struct a5_app_query):
		return a5_qsee_query(s, arg);
	case _IOWR(0x97, 3, struct a5_send32):
	case _IOWR(0x97, 3, struct a5_send64):
		return a5_km_send(s, cmd, arg);
	default:
		pr_info_ratelimited("PBAM00 QSEECom: unsupported ioctl %#x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations a5_qsee_fops = {
	.owner = THIS_MODULE,
	.open = a5_qsee_open,
	.release = a5_qsee_release,
	.unlocked_ioctl = a5_qsee_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice a5_qsee = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qseecom",
	.fops = &a5_qsee_fops,
};

static int a5_qsee_probe(struct platform_device *pdev)
{
	struct device_node *node;
	struct reserved_mem *pool;
	const u32 *version = dev_get_platdata(&pdev->dev);
	int ret;

	if (!version || !*version || *version == U32_MAX)
		return -ENODEV;
	node = of_find_node_by_path("/reserved-memory/a5-qsee-shm");
	if (!node)
		return -ENODEV;
	pool = of_reserved_mem_lookup(node);
	of_node_put(node);
	if (!pool || !pool->size || check_add_overflow(pool->base, pool->size, &shm_end))
		return -ENODEV;
	shm_start = pool->base;
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	dma_set_max_seg_size(&pdev->dev, DMA_BIT_MASK(32));
	a5_qsee.parent = &pdev->dev;
	ret = misc_register(&a5_qsee);
	if (!ret)
		dev_info(&pdev->dev, "PBAM00 QSEECom: control device ready, firmware %#x\n", *version);
	return ret;
}

static void a5_qsee_remove(struct platform_device *pdev)
{
	misc_deregister(&a5_qsee);
}

static struct platform_driver a5_qsee_driver = {
	.probe = a5_qsee_probe,
	.remove = a5_qsee_remove,
	.driver = {
		.name = "pbam00-qseecom",
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(a5_qsee_driver);
MODULE_IMPORT_NS("DMA_BUF");
