// SPDX-License-Identifier: GPL-2.0-only
/* A5 PBAM00 PMI632 LCDB bias rails. */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>

#define A5_LCDB_INT_RT_STATUS		0x10
#define A5_LCDB_VREG_OK			BIT(0)
#define A5_LCDB_SC_ERROR		BIT(1)
#define A5_LCDB_MODULE_RDY		0x45
#define A5_LCDB_MODULE_RDY_BIT		BIT(7)
#define A5_LCDB_ENABLE_CTL		0x46
#define A5_LCDB_MODULE_EN		BIT(7)
#define A5_LCDB_VREG_OK_TIMEOUT_US	100000
#define A5_LCDB_VREG_OK_POLL_US		1000
#define A5_LCDB_MAX_REGISTER		0x87

struct a5_lcdb {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock;
	unsigned int base;
	unsigned int users;
	int sc_irq;
};

struct a5_lcdb_rail {
	struct a5_lcdb *lcdb;
	bool active;
};

static int a5_lcdb_wait_vreg_ok(struct a5_lcdb *lcdb)
{
	unsigned int elapsed_us = 0;
	unsigned int val;
	int ret;

	while (elapsed_us < A5_LCDB_VREG_OK_TIMEOUT_US) {
		ret = regmap_read(lcdb->regmap,
				  lcdb->base + A5_LCDB_INT_RT_STATUS, &val);
		if (ret)
			return ret;
		if (val & A5_LCDB_VREG_OK)
			return 0;

		usleep_range(A5_LCDB_VREG_OK_POLL_US,
			     A5_LCDB_VREG_OK_POLL_US + 500);
		elapsed_us += A5_LCDB_VREG_OK_POLL_US;
	}

	dev_err(lcdb->dev, "timed out waiting for LCDB VREG_OK\n");
	return -ETIMEDOUT;
}

static int a5_lcdb_enable(struct regulator_dev *rdev)
{
	struct a5_lcdb_rail *rail = rdev_get_drvdata(rdev);
	struct a5_lcdb *lcdb = rail->lcdb;
	int rollback_ret;
	int ret = 0;

	mutex_lock(&lcdb->lock);
	if (rail->active)
		goto out_unlock;

	if (!lcdb->users) {
		ret = regmap_update_bits(lcdb->regmap,
					 lcdb->base + A5_LCDB_ENABLE_CTL,
					 A5_LCDB_MODULE_EN, A5_LCDB_MODULE_EN);
		if (ret)
			goto out_unlock;

		ret = a5_lcdb_wait_vreg_ok(lcdb);
		if (ret) {
			rollback_ret = regmap_update_bits(lcdb->regmap,
						  lcdb->base + A5_LCDB_ENABLE_CTL,
						  A5_LCDB_MODULE_EN, 0);
			if (rollback_ret)
				dev_err(lcdb->dev,
					"failed to roll back LCDB enable: %d\n",
					rollback_ret);
			goto out_unlock;
		}
	}

	lcdb->users++;
	rail->active = true;
out_unlock:
	mutex_unlock(&lcdb->lock);
	return ret;
}

static int a5_lcdb_disable(struct regulator_dev *rdev)
{
	struct a5_lcdb_rail *rail = rdev_get_drvdata(rdev);
	struct a5_lcdb *lcdb = rail->lcdb;
	int ret = 0;

	mutex_lock(&lcdb->lock);
	if (!rail->active)
		goto out_unlock;
	if (lcdb->users > 1) {
		lcdb->users--;
		rail->active = false;
		goto out_unlock;
	}
	if (!lcdb->users) {
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = regmap_update_bits(lcdb->regmap,
				 lcdb->base + A5_LCDB_ENABLE_CTL,
				 A5_LCDB_MODULE_EN, 0);
	if (!ret) {
		lcdb->users = 0;
		rail->active = false;
	}
out_unlock:
	mutex_unlock(&lcdb->lock);
	return ret;
}

static int a5_lcdb_is_enabled(struct regulator_dev *rdev)
{
	struct a5_lcdb_rail *rail = rdev_get_drvdata(rdev);
	struct a5_lcdb *lcdb = rail->lcdb;
	int active;

	mutex_lock(&lcdb->lock);
	active = rail->active;
	mutex_unlock(&lcdb->lock);
	return active;
}

static const struct regulator_ops a5_lcdb_ops = {
	.enable = a5_lcdb_enable,
	.disable = a5_lcdb_disable,
	.is_enabled = a5_lcdb_is_enabled,
};

static irqreturn_t a5_lcdb_sc_irq(int irq, void *data)
{
	struct a5_lcdb *lcdb = data;
	unsigned int val;

	if (!regmap_read(lcdb->regmap,
			 lcdb->base + A5_LCDB_INT_RT_STATUS, &val) &&
	    (val & A5_LCDB_SC_ERROR))
		dev_warn(lcdb->dev,
			 "PMI632 LCDB short-circuit status=0x%x\n", val);
	return IRQ_HANDLED;
}

static int a5_lcdb_register_rail(struct a5_lcdb *lcdb,
				 struct device_node *node, const char *match,
				 struct regulator_dev **rdev)
{
	struct regulator_desc *desc;
	struct a5_lcdb_rail *rail;
	struct regulator_config cfg = { };
	const char *name;

	if (!of_node_name_eq(node, match))
		return 0;
	if (of_property_read_string(node, "regulator-name", &name))
		return -EINVAL;

	desc = devm_kzalloc(lcdb->dev, sizeof(*desc), GFP_KERNEL);
	rail = devm_kzalloc(lcdb->dev, sizeof(*rail), GFP_KERNEL);
	if (!desc || !rail)
		return -ENOMEM;
	rail->lcdb = lcdb;
	desc->name = name;
	desc->of_match = match;
	desc->type = REGULATOR_VOLTAGE;
	desc->owner = THIS_MODULE;
	/* Keep the LK-programmed voltage; this driver only switches the rails. */
	desc->n_voltages = 0;
	desc->ops = &a5_lcdb_ops;

	cfg.dev = lcdb->dev;
	cfg.driver_data = rail;
	cfg.of_node = node;
	*rdev = devm_regulator_register(lcdb->dev, desc, &cfg);
	return IS_ERR(*rdev) ? PTR_ERR(*rdev) : 0;
}

static int a5_lcdb_probe(struct platform_device *pdev)
{
	struct a5_lcdb *lcdb;
	struct device_node *child;
	struct regulator_dev *ldo = NULL, *ncp = NULL;
	int ret;

	lcdb = devm_kzalloc(&pdev->dev, sizeof(*lcdb), GFP_KERNEL);
	if (!lcdb)
		return -ENOMEM;
	lcdb->dev = &pdev->dev;
	ret = of_property_read_u32_index(pdev->dev.of_node, "reg", 0,
					 &lcdb->base);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "missing LCDB register base\n");
	if (lcdb->base > 0xffff - A5_LCDB_MAX_REGISTER)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "invalid LCDB register base\n");

	lcdb->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!lcdb->regmap)
		return -EPROBE_DEFER;
	mutex_init(&lcdb->lock);

	/* Set MODULE_RDY without changing the voltage programmed by LK. */
	ret = regmap_update_bits(lcdb->regmap,
				 lcdb->base + A5_LCDB_MODULE_RDY,
				 A5_LCDB_MODULE_RDY_BIT,
				 A5_LCDB_MODULE_RDY_BIT);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to set LCDB MODULE_RDY\n");

	for_each_available_child_of_node(pdev->dev.of_node, child) {
		ret = a5_lcdb_register_rail(lcdb, child, "ldo", &ldo);
		if (ret)
			goto put_child;
		ret = a5_lcdb_register_rail(lcdb, child, "ncp", &ncp);
		if (ret)
			goto put_child;
	}
	if (!ldo || !ncp) {
		ret = -EINVAL;
		goto put_child;
	}

	lcdb->sc_irq = platform_get_irq_byname_optional(pdev, "sc-irq");
	if (lcdb->sc_irq < 0 && lcdb->sc_irq != -ENXIO &&
	    lcdb->sc_irq != -ENODEV)
		return dev_err_probe(&pdev->dev, lcdb->sc_irq,
				     "failed to get SC IRQ\n");
	if (lcdb->sc_irq >= 0) {
		ret = devm_request_threaded_irq(&pdev->dev, lcdb->sc_irq, NULL,
						a5_lcdb_sc_irq, IRQF_ONESHOT,
						"a5-lcdb-sc", lcdb);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "failed to request SC IRQ\n");
	}
	platform_set_drvdata(pdev, lcdb);
	dev_info(&pdev->dev,
		 "PMI632 LCDB at 0x%x ready; LK voltages preserved\n",
		 lcdb->base);
	return 0;

put_child:
	of_node_put(child);
	return ret;
}

static const struct of_device_id a5_lcdb_of_match[] = {
	{ .compatible = "qcom,qpnp-lcdb-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, a5_lcdb_of_match);

static struct platform_driver a5_lcdb_driver = {
	.probe = a5_lcdb_probe,
	.driver = {
		.name = "oppo-a5-pmi632-lcdb",
		.of_match_table = a5_lcdb_of_match,
	},
};
builtin_platform_driver(a5_lcdb_driver);

MODULE_DESCRIPTION("OPPO A5 PMI632 LCDB bias regulator");
MODULE_LICENSE("GPL");
