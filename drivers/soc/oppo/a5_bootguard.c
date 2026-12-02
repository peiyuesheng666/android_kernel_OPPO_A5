// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 early diagnostics. Legacy a5bootguard= only enables capture.
 * No boot deadline, recovery cookie, or automatic reboot is installed. */
#include <linux/a5_bootguard.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/sysfs.h>
#include <linux/kmsg_dump.h>

static bool capture_enabled, boot_completed;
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

	if (!READ_ONCE(capture_enabled) || (unsigned int)event >= A5_ICE_EVENT_COUNT)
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
	if (capture_enabled)
		WRITE_ONCE(fde_provision, BIT(3) | (stock_pipe << 4) | (wrapped << 2) | (ufs << 1) | sdcc);
}
EXPORT_SYMBOL_GPL(a5_guard_fde_provision);

void a5_guard_fde_map(bool matches_stock, bool matches_baseline)
{
	if (capture_enabled)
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
		capture_enabled = true;
	return 1;
}
__setup("a5bootguard=", a5_guard_setup);




static ssize_t boot_completed_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(boot_completed));
}

static void a5_replay_early(void);

static ssize_t boot_completed_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	mutex_lock(&guard_lock);
	if (!boot_completed) {
		boot_completed = true;
		a5_replay_early();
		a5_replay_fde();
		a5_replay_ice_timeline();
		pr_notice("A5BOOTLOG: Android boot completed\n");
	}
	mutex_unlock(&guard_lock);
	return count;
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

	if (!capture_enabled)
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

static int __init a5_guard_init(void)
{
	struct kobject *kobj;
	int ret;
	if (!capture_enabled)
		return 0;
	kobj = kobject_create_and_add("a5_bootguard", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_file(kobj, &completed_attr.attr);
	if (ret) {
		kobject_put(kobj);
		return ret;
	}
	pr_notice("A5BOOTLOG: early diagnostic capture enabled\n");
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
