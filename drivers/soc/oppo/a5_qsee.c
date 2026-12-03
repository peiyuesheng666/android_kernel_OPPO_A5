// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 vendor QSEECom version and application discovery ABI. */
#include <linux/compat.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>

struct a5_app_query {
	char name[64];
	__u32 id, arch;
};

static long a5_qsee_query(void __user *arg)
{
	struct a5_app_query query;
	int ret;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;
	if (!query.name[0] || !memchr(query.name, '\0', sizeof(query.name)))
		return -EINVAL;
	ret = qcom_scm_qseecom_app_get_id(query.name, &query.id);
	/* A.35 interprets zero as absent and EEXIST with output as loaded. */
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;
	query.arch = 0; /* A preloaded application's ELF class is unknown. */
	return copy_to_user(arg, &query, sizeof(query)) ? -EFAULT : -EEXIST;
}

static long a5_qsee_ioctl(struct file *file, unsigned int cmd, unsigned long addr)
{
	void __user *arg = (void __user *)addr;

	switch (cmd) {
	case _IOWR(0x97, 10, __u32):
		/* QSEOS 1.4 ABI selector, distinct from the SCM feature version. */
		return put_user(0x14, (__u32 __user *)arg);
	case _IOWR(0x97, 15, struct a5_app_query):
		return a5_qsee_query(arg);
	default:
		pr_info_ratelimited("PBAM00 QSEECom: unsupported ioctl %#x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations a5_qsee_fops = {
	.owner = THIS_MODULE,
	.open = nonseekable_open,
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
	const u32 *version = dev_get_platdata(&pdev->dev);
	int ret;

	if (!version || !*version || *version == U32_MAX)
		return -ENODEV;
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
