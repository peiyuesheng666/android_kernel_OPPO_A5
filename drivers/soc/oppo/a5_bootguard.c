// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 experimental boot deadline; enabled only by a5bootguard=seconds. */
#include <linux/reboot.h>
#include <linux/a5_bootguard.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/sysfs.h>
#include <linux/kmsg_dump.h>
#include <linux/io.h>
#include <linux/of_address.h>

extern int msm_a5_bootguard_reason(bool recovery);
static unsigned int timeout;
static bool boot_completed, recovery_armed;
static DEFINE_MUTEX(guard_lock);
static unsigned int fde_provision, fde_map;
static DEFINE_RAW_SPINLOCK(ice_event_lock);
static u64 ice_first_us[A5_ICE_EVENT_COUNT];
static u32 ice_first_gcc[A5_ICE_EVENT_COUNT];
#if IS_ENABLED(CONFIG_ARCH_MSM8953)
extern u32 a5_sdcc1_gcc_running(void);
#else
static inline u32 a5_sdcc1_gcc_running(void) { return ~0U; }
#endif
static unsigned int ice_pre_cmd_resets, ice_pre_cmd_clock_off;

void a5_guard_ice_event(enum a5_ice_event event)
{
	unsigned long flags;

	if (!READ_ONCE(timeout) || (unsigned int)event >= A5_ICE_EVENT_COUNT)
		return;
	raw_spin_lock_irqsave(&ice_event_lock, flags);
	if (event == A5_ICE_RESET || event == A5_ICE_CLOCK_OFF) {
		if (!ice_first_us[A5_ICE_SET] || ice_first_us[A5_ICE_CMD])
			goto out;
		if (event == A5_ICE_RESET)
			ice_pre_cmd_resets++;
		else
			ice_pre_cmd_clock_off++;
	}
	if (!ice_first_us[event]) {
		ice_first_us[event] = ktime_to_us(ktime_get_boottime());
		if (event == A5_ICE_SET || event == A5_ICE_RELEASE || event == A5_ICE_CMD)
			ice_first_gcc[event] = a5_sdcc1_gcc_running();
	}
out:
	raw_spin_unlock_irqrestore(&ice_event_lock, flags);
}
EXPORT_SYMBOL_GPL(a5_guard_ice_event);

static void a5_replay_ice_timeline(void)
{
	u64 first[A5_ICE_EVENT_COUNT];
	u32 gcc[A5_ICE_EVENT_COUNT];
	unsigned int resets, clocks;
	unsigned long flags;

	raw_spin_lock_irqsave(&ice_event_lock, flags);
	memcpy(first, ice_first_us, sizeof(first));
	memcpy(gcc, ice_first_gcc, sizeof(gcc));
	resets = ice_pre_cmd_resets;
	clocks = ice_pre_cmd_clock_off;
	raw_spin_unlock_irqrestore(&ice_event_lock, flags);
	pr_notice("A5 ICE timeline us: set=%llu release=%llu cmd=%llu reset=%llu/%u host_drop=%llu/%u gcc_set_release_cmd=%x/%x/%x\n",
		  first[A5_ICE_SET], first[A5_ICE_RELEASE], first[A5_ICE_CMD],
		  first[A5_ICE_RESET], resets, first[A5_ICE_CLOCK_OFF], clocks,
		  first[A5_ICE_SET] ? gcc[A5_ICE_SET] : ~0U,
		  first[A5_ICE_RELEASE] ? gcc[A5_ICE_RELEASE] : ~0U,
		  first[A5_ICE_CMD] ? gcc[A5_ICE_CMD] : ~0U);
}

void a5_guard_fde_provision(bool sdcc, bool ufs, bool wrapped, bool stock_pipe)
{
	if (timeout)
		WRITE_ONCE(fde_provision, BIT(3) | (stock_pipe << 4) | (wrapped << 2) | (ufs << 1) | sdcc);
}
EXPORT_SYMBOL_GPL(a5_guard_fde_provision);

void a5_guard_fde_map(bool matches_stock, bool matches_baseline)
{
	if (timeout)
		WRITE_ONCE(fde_map, BIT(2) | (matches_baseline << 1) | matches_stock);
}
EXPORT_SYMBOL_GPL(a5_guard_fde_map);

static void a5_replay_fde(void)
{
	unsigned int provision = READ_ONCE(fde_provision);
	unsigned int map = READ_ONCE(fde_map);

	pr_notice("A5 FDE retained: provision_valid=%u sdcc=%u ufs=%u wrapped=%u firmware_selector_stock=%u map_valid=%u selector_matches_stock=%u selector_matches_baseline=%u\n",
		  !!(provision & BIT(3)), !!(provision & BIT(0)),
		  !!(provision & BIT(1)), !!(provision & BIT(2)),
		  !!(provision & BIT(4)), !!(map & BIT(2)), !!(map & BIT(0)), !!(map & BIT(1)));
}

static int __init a5_guard_setup(char *value)
{
	unsigned int seconds;
	if (!kstrtouint(value, 10, &seconds) && seconds >= 30 && seconds <= 600)
		timeout = seconds;
	return 1;
}
__setup("a5bootguard=", a5_guard_setup);

/* Seed LK's warm-reset reason before starting the device drivers. The
 * normal bootguard still arms the PMIC once its driver becomes available. */
static int __init a5_guard_arm_imem(void)
{
	struct device_node *np;
	void __iomem *reason;

	if (!timeout)
		return 0;
	np = of_find_compatible_node(NULL, NULL, "qcom,msm-imem-restart_reason");
	if (!np)
		return -ENODEV;
	reason = of_iomap(np, 0);
	of_node_put(np);
	if (!reason)
		return -ENOMEM;
	writel(0x77665502, reason);
	readl(reason);
	iounmap(reason);
	pr_notice("A5BOOTGUARD: early IMEM recovery reason armed\n");
	return 0;
}
early_initcall(a5_guard_arm_imem);


static ssize_t boot_completed_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(boot_completed));
}

static ssize_t boot_completed_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	int ret = 0;
	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	mutex_lock(&guard_lock);
	if (recovery_armed)
		ret = msm_a5_bootguard_reason(false);
	if (!ret) {
		boot_completed = true;
		recovery_armed = false;
		pr_notice("A5BOOTGUARD: Android boot completed, disarmed\n");
	}
	mutex_unlock(&guard_lock);
	return ret ? ret : count;
}
static struct kobj_attribute completed_attr =
	__ATTR(boot_completed, 0600, boot_completed_show, boot_completed_store);

/* Keep selected early evidence even if deferred probes fill the ring. */
#define A5_EARLY_ROWS 48
#define A5_EARLY_WIDTH 224
static char a5_early[A5_EARLY_ROWS][A5_EARLY_WIDTH];
static unsigned int a5_early_count;

static int __init a5_capture_early(void)
{
	struct kmsg_dumper iter = { .active = true };
	char line[A5_EARLY_WIDTH];
	unsigned int count = 0, scanned;
	size_t len;

	if (!timeout)
		return 0;
	kmsg_dump_rewind(&iter);
	for (scanned = 0; scanned < 4096 && count < A5_EARLY_ROWS; scanned++) {
		if (!kmsg_dump_get_line(&iter, false, line, sizeof(line) - 1, &len))
			break;
		line[len] = '\0';
		if (!strstr(line, "mmc0") && !strstr(line, "7824900") &&
		    !strstr(line, "qpnp-rtc") && !strstr(line, "smb5") &&
		    !strstr(line, "ldoa5:") && !strstr(line, "ldoa8:"))
			continue;
		memcpy(a5_early[count++], line, len + 1);
	}
	smp_store_release(&a5_early_count, count);
	return 0;
}
late_initcall_sync(a5_capture_early);

static void a5_replay_early(void)
{
	unsigned int i, count = smp_load_acquire(&a5_early_count);

	for (i = 0; i < count; i++)
		pr_notice("A5EARLY: %s", a5_early[i]);
}

static int a5_guard_thread(void *unused)
{
	u64 deadline = ktime_get_boottime_ns() + (u64)timeout * NSEC_PER_SEC;
	int ret;
	for (;;) {
		mutex_lock(&guard_lock);
		if (boot_completed) {
			mutex_unlock(&guard_lock);
			return 0;
		}
		if (!recovery_armed) {
			ret = msm_a5_bootguard_reason(true);
			if (!ret) {
				recovery_armed = true;
				pr_notice("A5BOOTGUARD: PMIC/IMEM recovery reason armed\n");
			}
		}
		if (ktime_get_boottime_ns() >= deadline) {
			bool armed = recovery_armed;

			mutex_unlock(&guard_lock);
			pr_emerg("A5BOOTGUARD: no sys.boot_completed after %u seconds; restarting to recovery\n",
				 timeout);
			a5_replay_early();
			a5_replay_fde();
			a5_replay_ice_timeline();
			kmsg_dump(KMSG_DUMP_OOPS);
			/* Do not reset before the log partition commit completes.
			 * Retain the running kernel and retry if storage is unavailable.
			 * Hardware resets/panics cannot use this sleepable path.
			 */
			while ((ret = a5_bootlog_commit())) {
				pr_emerg("A5BOOTGUARD: log commit failed (%d); recovery reset deferred\n", ret);
				msleep(5000);
			}
			/* Avoid waiting on suspended or wedged device drivers. */
			if (armed)
				emergency_restart();
			kernel_restart("recovery");
			panic("A5BOOTGUARD: recovery restart returned");
		}
		mutex_unlock(&guard_lock);
		msleep(500);
	}
}

static int __init a5_guard_init(void)
{
	struct kobject *kobj;
	struct task_struct *task;
	int ret;
	if (!timeout)
		return 0;
	kobj = kobject_create_and_add("a5_bootguard", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_file(kobj, &completed_attr.attr);
	if (ret) {
		kobject_put(kobj);
		return ret;
	}
	pr_notice("A5BOOTGUARD: armed for %u seconds\n", timeout);
	task = kthread_run(a5_guard_thread, NULL, "a5-bootguard");
	if (IS_ERR(task)) {
		sysfs_remove_file(kobj, &completed_attr.attr);
		kobject_put(kobj);
		return PTR_ERR(task);
	}
	return 0;
}
subsys_initcall(a5_guard_init);


static bool a5_bootcrumb;

static int __init a5_bootcrumb_setup(char *value)
{
	a5_bootcrumb = !strcmp(value, "1");
	return 1;
}
__setup("a5bootcrumb=", a5_bootcrumb_setup);

/* Use existing pstore OOPS slots, without generating an oops or resetting. */
#define A5_BOOT_CRUMB(stage, hook) \
static int __init a5_bootcrumb_##stage(void) \
{ \
	if (a5_bootcrumb) { \
		pr_notice("A5BOOTCRUMB: init stage " #stage "\n"); \
		kmsg_dump(KMSG_DUMP_OOPS); \
	} \
	return 0; \
} \
hook(a5_bootcrumb_##stage)

A5_BOOT_CRUMB(postcore, postcore_initcall_sync);
A5_BOOT_CRUMB(arch, arch_initcall_sync);
A5_BOOT_CRUMB(subsys, subsys_initcall_sync);
A5_BOOT_CRUMB(fs, fs_initcall_sync);
A5_BOOT_CRUMB(device, device_initcall_sync);
A5_BOOT_CRUMB(late, late_initcall_sync);
