// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 PMIC Recovery reset. Keep the upstream reset drivers unchanged.
 *
 * Pre-arm the PON reason and warm-reset configuration while SPMI is alive.
 * The final atomic restart handler deliberately performs no SPMI/regmap I/O:
 * another CPU may have stopped while holding one of those locks in a panic.
 * Normal restarts re-arm through the blocking reboot notifier instead.
 */
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/kmsg_dump.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include "a5_bootguard.h"
#include "a5_reset.h"

#define A5_PON_BASE             0x800
#define A5_PON_REVISION2        (A5_PON_BASE + 0x01)
#define A5_PON_SUBTYPE          (A5_PON_BASE + 0x05)
#define A5_PON_RESET_CTL        (A5_PON_BASE + 0x5a)
#define A5_PON_RESET_CTL2       (A5_PON_BASE + 0x5b)
#define A5_PON_SOFT_RB_SPARE    (A5_PON_BASE + 0x8f)
#define A5_PON_PRIMARY          0x01
#define A5_PON_1REG             0x03
#define A5_PON_REASON_MASK      GENMASK(7, 2)
#define A5_PON_REASON_RECOVERY  (1 << 2)
#define A5_PON_RESET_ENABLE     BIT(7)
#define A5_PON_RESET_TYPE_MASK  GENMASK(3, 0)
#define A5_PON_WARM_RESET       0x01

struct a5_reset {
	struct device *dev;
	struct regmap *map;
	void __iomem *ps_hold;
	void __iomem *reason;
	unsigned int enable_reg;
	unsigned int saved_ctl, saved_enable, saved_reason;
	bool completed, ready;
	struct notifier_block reboot_nb;
	struct notifier_block restart_nb;
};

/* Built-in board driver: the object remains live after probe succeeds. */
static struct a5_reset *a5_reset_device;

static void a5_reset_cookie(struct a5_reset *reset, bool recovery)
{
	writel(recovery ? 0x77665502 : 0x77665501, reset->reason);
	readl(reset->reason);
}

static int a5_reset_arm_pon(struct a5_reset *reset)
{
	unsigned int value;
	int ret;

	ret = regmap_update_bits(reset->map, A5_PON_SOFT_RB_SPARE,
				 A5_PON_REASON_MASK, A5_PON_REASON_RECOVERY);
	if (ret)
		return ret;
	/* Same Gen1 PS_HOLD sequence as the working A5 4.19 PON driver. */
	ret = regmap_update_bits(reset->map, reset->enable_reg,
				 A5_PON_RESET_ENABLE, 0);
	if (ret)
		return ret;
	udelay(500);
	ret = regmap_update_bits(reset->map, A5_PON_RESET_CTL,
				 A5_PON_RESET_TYPE_MASK, A5_PON_WARM_RESET);
	if (ret)
		return ret;
	ret = regmap_update_bits(reset->map, reset->enable_reg,
				 A5_PON_RESET_ENABLE, A5_PON_RESET_ENABLE);
	if (ret)
		return ret;
	ret = regmap_read(reset->map, A5_PON_SOFT_RB_SPARE, &value);
	if (ret || (value & A5_PON_REASON_MASK) != A5_PON_REASON_RECOVERY)
		return ret ? ret : -EIO;
	a5_reset_cookie(reset, true);
	return 0;
}

static void a5_reset_restore_pon(struct a5_reset *reset)
{
	int ret = 0;

	ret |= regmap_write(reset->map, A5_PON_RESET_CTL, reset->saved_ctl);
	if (reset->enable_reg != A5_PON_RESET_CTL)
		ret |= regmap_write(reset->map, reset->enable_reg,
				    reset->saved_enable);
	ret |= regmap_write(reset->map, A5_PON_SOFT_RB_SPARE,
			    reset->saved_reason);
	if (ret)
		dev_err(reset->dev, "failed to restore PON after setup error\n");
}

static int a5_reset_reboot(struct notifier_block *nb,
			   unsigned long action, void *cmd)
{
	struct a5_reset *reset = container_of(nb, struct a5_reset, reboot_nb);
	int ret;

	if (action != SYS_RESTART || READ_ONCE(reset->completed) ||
	    !a5_bootguard_is_armed())
		return NOTIFY_DONE;
	/* Priority -255: run after qcom-pon's ordinary reboot-mode notifier. */
	ret = a5_reset_arm_pon(reset);
	if (ret)
		dev_emerg(reset->dev, "re-arm PMIC Recovery failed: %d\n", ret);
	return NOTIFY_DONE;
}

static int a5_reset_restart(struct notifier_block *nb,
			    unsigned long action, void *cmd)
{
	struct a5_reset *reset = container_of(nb, struct a5_reset, restart_nb);

	if (!READ_ONCE(reset->ready) || READ_ONCE(reset->completed) ||
	    !a5_bootguard_is_armed())
		return NOTIFY_DONE;
	a5_reset_cookie(reset, true);
	pr_emerg("A5RESET: prearmed PMIC warm reset to Recovery; dropping PS_HOLD\n");
	/* Preserve the final reset decision before power control removes CPUs. */
	kmsg_dump(KMSG_DUMP_OOPS);
	writel(0, reset->ps_hold);
	readl(reset->ps_hold);
	mdelay(1000);
	pr_emerg("A5RESET: PS_HOLD reset returned; falling back to firmware reset\n");
	return NOTIFY_DONE;
}

bool a5_reset_is_ready(void)
{
	struct a5_reset *reset = READ_ONCE(a5_reset_device);

	return reset && READ_ONCE(reset->ready) &&
		!READ_ONCE(reset->completed);
}

int a5_reset_set_boot_completed(void)
{
	struct a5_reset *reset = READ_ONCE(a5_reset_device);
	int ret;

	if (!reset)
		return -ENODEV;
	ret = regmap_update_bits(reset->map, A5_PON_SOFT_RB_SPARE,
				 A5_PON_REASON_MASK, 0);
	if (ret)
		return ret;
	/* Only disarm after the PMIC write succeeds. Keep warm-reset policy. */
	WRITE_ONCE(reset->completed, true);
	return 0;
}

static void __iomem *a5_reset_map(struct device *dev, const char *property,
				phys_addr_t expected)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base;
	int ret;

	np = of_parse_phandle(dev->of_node, property, 0);
	if (!np)
		return ERR_PTR(-EINVAL);
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret || res.start != expected || resource_size(&res) != 4)
		return ERR_PTR(-EINVAL);
	/* Both regions already have upstream/bootguard owners; map, do not
	 * claim their resources a second time. Board addresses are checked.
	 */
	base = devm_ioremap(dev, res.start, resource_size(&res));
	return base ? base : ERR_PTR(-ENOMEM);
}

static int a5_reset_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct a5_reset *reset;
	unsigned int sid, base, subtype, revision;
	int ret;

	if (!a5_bootguard_is_armed() || !dev->parent ||
	    !of_device_is_compatible(dev->parent->of_node, "qcom,pm8953"))
		return -ENODEV;
	ret = of_property_read_u32_index(dev->parent->of_node, "reg", 0, &sid);
	if (ret || sid != 0)
		return -EINVAL;
	ret = of_property_read_u32(dev->of_node, "reg", &base);
	if (ret || base != A5_PON_BASE)
		return -EINVAL;
	if (READ_ONCE(a5_reset_device))
		return -EBUSY;
	reset = devm_kzalloc(dev, sizeof(*reset), GFP_KERNEL);
	if (!reset)
		return -ENOMEM;
	reset->dev = dev;
	reset->map = dev_get_regmap(dev->parent, NULL);
	if (!reset->map)
		return -EPROBE_DEFER;
	if (regmap_might_sleep(reset->map))
		return -EINVAL;
	ret = regmap_read(reset->map, A5_PON_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != A5_PON_PRIMARY && subtype != A5_PON_1REG)
		return dev_err_probe(dev, -ENODEV, "unsupported PON subtype %u\n", subtype);
	ret = regmap_read(reset->map, A5_PON_REVISION2, &revision);
	if (ret)
		return ret;
	reset->enable_reg = subtype == A5_PON_PRIMARY && revision == 0 ?
		A5_PON_RESET_CTL : A5_PON_RESET_CTL2;
	reset->ps_hold = a5_reset_map(dev, "oppo,ps-hold", 0x004ab000);
	if (IS_ERR(reset->ps_hold))
		return PTR_ERR(reset->ps_hold);
	reset->reason = a5_reset_map(dev, "oppo,restart-reason", 0x0860065c);
	if (IS_ERR(reset->reason))
		return PTR_ERR(reset->reason);
	ret = regmap_read(reset->map, A5_PON_RESET_CTL, &reset->saved_ctl);
	if (ret)
		return ret;
	ret = regmap_read(reset->map, reset->enable_reg, &reset->saved_enable);
	if (ret)
		return ret;
	ret = regmap_read(reset->map, A5_PON_SOFT_RB_SPARE, &reset->saved_reason);
	if (ret)
		return ret;
	reset->reboot_nb.notifier_call = a5_reset_reboot;
	reset->reboot_nb.priority = -255;
	reset->restart_nb.notifier_call = a5_reset_restart;
	reset->restart_nb.priority = 256;
	ret = register_reboot_notifier(&reset->reboot_nb);
	if (ret)
		return ret;
	ret = register_restart_handler(&reset->restart_nb);
	if (ret)
		goto unregister_reboot;
	ret = a5_reset_arm_pon(reset);
	if (ret)
		goto restore_pon;
	platform_set_drvdata(pdev, reset);
	WRITE_ONCE(a5_reset_device, reset);
	WRITE_ONCE(reset->ready, true);
	dev_notice(dev, "PMIC SID0 Gen1 PON subtype=%u revision=%u prearmed for Recovery warm reset\n",
		   subtype, revision);
	/* The board may now attach devices whose probe previously panicked. */
	a5_bootguard_reset_ready();
	return 0;

restore_pon:
	a5_reset_restore_pon(reset);
	unregister_restart_handler(&reset->restart_nb);
unregister_reboot:
	unregister_reboot_notifier(&reset->reboot_nb);
	return ret;
}

static const struct of_device_id a5_reset_match[] = {
	{ .compatible = "oppo,pbam00-recovery-reset" },
	{ }
};

static struct platform_driver a5_reset_driver = {
	.probe = a5_reset_probe,
	.driver = {
		.name = "oppo-a5-pmic-reset",
		.of_match_table = a5_reset_match,
	},
};
builtin_platform_driver(a5_reset_driver);
