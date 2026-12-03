// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 ACK boot deadline, explicitly enabled by a5bootguard=seconds.
 * Only A5 board resources are used. A non-schedulable kernel or a bootloader
 * hang cannot be recovered by this software deadline.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kmsg_dump.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include "a5_reset.h"
#include <linux/reboot.h>
#include <linux/sysfs.h>
#include "a5_bootguard.h"

static unsigned int timeout;
static bool boot_completed, expired, commit_started;
static int commit_result = -EINPROGRESS;
static void __iomem *restart_reason;
static DEFINE_MUTEX(guard_lock);

static int __init a5_guard_setup(char *value)
{
	unsigned int seconds;

	if (!kstrtouint(value, 10, &seconds) && seconds >= 30 && seconds <= 600)
		timeout = seconds;
	return 1;
}
__setup("a5bootguard=", a5_guard_setup);

static void a5_guard_cookie(bool recovery)
{
	writel(recovery ? 0x77665502 : 0x77665501, restart_reason);
	readl(restart_reason);
}

/* A panic can occur before platform drivers and before the deadline.
 * Reassert the destination both at panic time and after ordinary reboot-mode
 * notifiers. This is atomic MMIO only: no mutex, eMMC or SPMI operation here.
 * PSCI 1.0 may still cold-reset IMEM; the host probe launcher must additionally
 * use a persistent bootloader fallback when the firmware supports it.
 */
static int a5_guard_reset(struct notifier_block *nb, unsigned long mode, void *cmd)
{
	if (restart_reason && !READ_ONCE(boot_completed)) {
		a5_guard_cookie(true);
		reboot_mode = REBOOT_WARM;
		pr_emerg("A5BOOTGUARD: reassert recovery at final restart\n");
	}
	return NOTIFY_DONE;
}

static int a5_guard_panic(struct notifier_block *nb, unsigned long event, void *data)
{
	if (restart_reason && !READ_ONCE(boot_completed)) {
		a5_guard_cookie(true);
		reboot_mode = REBOOT_WARM;
		pr_emerg("A5BOOTGUARD: early panic; recovery destination rearmed\n");
	}
	return NOTIFY_DONE;
}

static struct notifier_block a5_guard_reset_nb = {
	.notifier_call = a5_guard_reset,
	.priority = 255,
};
static struct notifier_block a5_guard_panic_nb = {
	.notifier_call = a5_guard_panic,
	.priority = INT_MAX,
};

static int a5_final_thread(void *unused)
{
	WRITE_ONCE(commit_result, a5_bootlog_commit());
	return 0;
}

static int a5_guard_thread(void *unused)
{
	u64 deadline = (u64)timeout * NSEC_PER_SEC;
	struct task_struct *task;
	u64 now;

	for (;;) {
		mutex_lock(&guard_lock);
		if (boot_completed) {
			mutex_unlock(&guard_lock);
			return 0;
		}
		now = ktime_get_boottime_ns();
		/* Run sleepable disk I/O separately, so a stuck eMMC cannot stop
		 * the requested deadline. Earlier periodic snapshots stay intact.
		 */
		if (!commit_started && now + 2 * NSEC_PER_SEC >= deadline) {
			commit_started = true;
			pr_emerg("A5BOOTGUARD: deadline approaching; preserving failure log\n");
			kmsg_dump(KMSG_DUMP_OOPS);
			task = kthread_run(a5_final_thread, NULL, "a5-final-log");
			if (IS_ERR(task))
				WRITE_ONCE(commit_result, PTR_ERR(task));
		}
		if (now >= deadline) {
			expired = true;
			a5_guard_cookie(true);
			mutex_unlock(&guard_lock);
			pr_emerg("A5BOOTGUARD: %u-second deadline expired, final_status=%d; recovery reset\n",
				 timeout, READ_ONCE(commit_result));
			kmsg_dump(KMSG_DUMP_OOPS);
			/* The early IMEM cookie survives this reset. Avoid device
			 * shutdown callbacks which may be the reason boot got stuck.
			 */
			reboot_mode = REBOOT_WARM;
			a5_cache_trace_deadline(timeout);
			emergency_restart();
			panic("A5BOOTGUARD: recovery reset returned");
		}
		mutex_unlock(&guard_lock);
		msleep(100);
	}
}

bool a5_bootguard_is_armed(void)
{
	return timeout && restart_reason && !READ_ONCE(boot_completed);
}

/* Keep the upstream TLMM implementation, but only bind it once the PMIC
 * fallback is armed. The captured GPIO fault then cannot preempt setup of
 * its own recovery path. No registers or functional pin descriptions change.
 */
void a5_bootguard_reset_ready(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	const char *driver = "msm8953-pinctrl";
	int ret;

	np = of_find_compatible_node(NULL, NULL, "oppo,pbam00-deferred-tlmm");
	if (!np)
		return;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev) {
		pr_err("A5BOOTGUARD: deferred TLMM device not found\n");
		return;
	}
	ret = device_set_driver_override(&pdev->dev, driver);
	if (!ret)
		ret = device_attach(&pdev->dev);
	pr_notice("A5BOOTGUARD: releasing upstream TLMM; bind result=%d\n", ret);
	put_device(&pdev->dev);
}

static int __init a5_guard_early(void)
{
	struct device_node *np;
	struct task_struct *task;
	struct resource res;
	int ret;

	if (!timeout || !a5_diagnostics_present())
		return 0;
	np = of_find_compatible_node(NULL, NULL, "oppo,pbam00-bootguard");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret || res.start != 0x0860065c || resource_size(&res) != 4)
		return -EINVAL;
	restart_reason = ioremap(res.start, resource_size(&res));
	if (!restart_reason)
		return -ENOMEM;
	ret = register_restart_handler(&a5_guard_reset_nb);
	if (ret)
		goto unmap;
	ret = atomic_notifier_chain_register(&panic_notifier_list, &a5_guard_panic_nb);
	if (ret) {
		unregister_restart_handler(&a5_guard_reset_nb);
		goto unmap;
	}
	a5_guard_cookie(true);
	pr_notice("A5BOOTGUARD: A5 IMEM recovery cookie armed; deadline=%us from kernel boot\n", timeout);
	task = kthread_run(a5_guard_thread, NULL, "a5-bootguard");
	if (IS_ERR(task)) {
		ret = PTR_ERR(task);
		atomic_notifier_chain_unregister(&panic_notifier_list, &a5_guard_panic_nb);
		unregister_restart_handler(&a5_guard_reset_nb);
		a5_guard_cookie(false);
		goto unmap;
	}
	return 0;
unmap:
	iounmap(restart_reason);
	restart_reason = NULL;
	return ret;
}
early_initcall(a5_guard_early);

static ssize_t boot_completed_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(boot_completed));
}

static ssize_t boot_completed_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	mutex_lock(&guard_lock);
	if (expired) {
		mutex_unlock(&guard_lock);
		return -ETIME;
	}
	/* Clear the prearmed PMIC reason before reporting successful disarm. */
	{
		int ret = a5_reset_set_boot_completed();

		if (ret) {
			mutex_unlock(&guard_lock);
			return ret;
		}
	}
	boot_completed = true;
	a5_guard_cookie(false);
	pr_notice("A5BOOTGUARD: Android boot completed, disarmed\n");
	mutex_unlock(&guard_lock);
	return count;
}
static struct kobj_attribute completed_attr =
	__ATTR(boot_completed, 0600, boot_completed_show, boot_completed_store);

static ssize_t status_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "timeout=%u boot_completed=%u expired=%u final_started=%u final_status=%d\n",
			timeout, READ_ONCE(boot_completed), READ_ONCE(expired),
			READ_ONCE(commit_started), READ_ONCE(commit_result));
}
static struct kobj_attribute status_attr = __ATTR_RO(status);

static int __init a5_guard_sysfs(void)
{
	struct kobject *kobj;
	int ret;

	if (!restart_reason)
		return 0;
	kobj = kobject_create_and_add("a5_bootguard", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_file(kobj, &completed_attr.attr);
	if (!ret)
		ret = sysfs_create_file(kobj, &status_attr.attr);
	if (ret) {
		sysfs_remove_file(kobj, &completed_attr.attr);
		kobject_put(kobj);
	}
	return ret;
}
subsys_initcall(a5_guard_sysfs);

/* Capture initcall progress into the A5-only ramoops area without causing an
 * oops. The ordinary printk console also continuously records early messages.
 */
#define A5_CRUMB(stage, hook) \
static int __init a5_crumb_##stage(void) \
{ \
	if (restart_reason) { \
		pr_notice("A5BOOTCRUMB: ACK init stage " #stage "\n"); \
		kmsg_dump(KMSG_DUMP_OOPS); \
	} \
	return 0; \
} \
hook(a5_crumb_##stage)

A5_CRUMB(postcore, postcore_initcall_sync);
A5_CRUMB(arch, arch_initcall_sync);
A5_CRUMB(subsys, subsys_initcall_sync);
A5_CRUMB(fs, fs_initcall_sync);
A5_CRUMB(device, device_initcall_sync);
A5_CRUMB(late, late_initcall_sync);

static int __init a5_guard_unarmed_tlmm(void)
{
	if (!timeout && a5_diagnostics_present())
		a5_bootguard_reset_ready();
	return 0;
}
late_initcall(a5_guard_unarmed_tlmm);
