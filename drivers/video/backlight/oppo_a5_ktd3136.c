// SPDX-License-Identifier: GPL-2.0-only
/*
 * Opt-in OPPO A5 PBAM00 (18031) Kinetic KTD3136 external LED backlight boost
 * driver (I2C2 @ 0x36, BL_EN GPIO46).
 *
 * The running PBAM00 (18031) 4.9 DT names this node "lm3697", while reading
 * register 0x00 on live hardware returns 0x18 (KTD3136) with registers
 * 0x02..0x09 programmed for external PWM dimming (driven by NT36525 CABC_PWM
 * via DCS 0x51). This driver follows the incell panel power state via
 * drm_panel_follower so BOE LSI7AT0 and panel0-backlight stay unchanged.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <drm/drm_panel.h>

#define KTD3136_REG_DEV_ID		0x00
#define KTD3136_DEV_ID_VALUE		0x18
#define KTD3136_REG_MODE		0x02
#define KTD3136_REG_CTRL		0x03
#define KTD3136_REG_BRT_LSB		0x04
#define KTD3136_REG_BRT_MSB		0x05
#define KTD3136_REG_PWM			0x06
#define KTD3136_REG_TURN_ON		0x07
#define KTD3136_REG_RAMP		0x08
#define KTD3136_REG_EXT_CFG		0x09

/* Verified live from PBAM00 (18031) 4.9 /dev/i2c-2 @ 0x36 (external PWM mode). */
struct ktd3136_reg_val {
	u8 reg;
	u8 val;
};

static const struct ktd3136_reg_val ktd3136_pwm_init[] = {
	{ KTD3136_REG_CTRL,    0x28 },
	{ KTD3136_REG_BRT_LSB, 0x01 },
	{ KTD3136_REG_BRT_MSB, 0xd5 },
	{ KTD3136_REG_PWM,     0x23 },
	{ KTD3136_REG_TURN_ON, 0x00 },
	{ KTD3136_REG_RAMP,    0x10 },
	{ KTD3136_REG_EXT_CFG, 0x5f },
	{ KTD3136_REG_MODE,    0xa9 },
};

struct a5_ktd3136 {
	struct i2c_client *client;
	struct gpio_desc *enable_gpio;
	struct drm_panel_follower follower;
	struct mutex lock;
};

static int a5_ktd3136_enable(struct a5_ktd3136 *bl)
{
	struct device *dev = &bl->client->dev;
	unsigned int i;
	int id, ret;

	mutex_lock(&bl->lock);
	/* Always pulse BL_EN low->high so stale LK/previous-OS state is cleared. */
	gpiod_set_value_cansleep(bl->enable_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(bl->enable_gpio, 1);
	usleep_range(2000, 3000);

	id = i2c_smbus_read_byte_data(bl->client, KTD3136_REG_DEV_ID);
	if (id < 0) {
		dev_err(dev, "failed to read KTD3136 device ID: %d\n", id);
		ret = id;
		goto out_unlock;
	}
	if (id != KTD3136_DEV_ID_VALUE) {
		dev_warn(dev, "unexpected backlight IC ID 0x%02x (expected 0x%02x); leaving unconfigured\n",
			 id, KTD3136_DEV_ID_VALUE);
		ret = 0;
		goto out_unlock;
	}

	for (i = 0; i < ARRAY_SIZE(ktd3136_pwm_init); i++) {
		ret = i2c_smbus_write_byte_data(bl->client,
						ktd3136_pwm_init[i].reg,
						ktd3136_pwm_init[i].val);
		if (ret < 0) {
			dev_err(dev, "failed to write reg 0x%02x=0x%02x: %d\n",
				ktd3136_pwm_init[i].reg,
				ktd3136_pwm_init[i].val, ret);
			goto out_unlock;
		}
	}

	dev_info(dev, "KTD3136 (id=0x%02x) PWM backlight enabled\n", id);
	ret = 0;

out_unlock:
	mutex_unlock(&bl->lock);
	return ret;
}

static void a5_ktd3136_disable(struct a5_ktd3136 *bl)
{
	mutex_lock(&bl->lock);
	i2c_smbus_write_byte_data(bl->client, KTD3136_REG_MODE, 0x00);
	gpiod_set_value_cansleep(bl->enable_gpio, 0);
	mutex_unlock(&bl->lock);
}

static int a5_ktd3136_panel_prepared(struct drm_panel_follower *follower)
{
	struct a5_ktd3136 *bl = container_of(follower, struct a5_ktd3136, follower);

	return a5_ktd3136_enable(bl);
}

static int a5_ktd3136_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct a5_ktd3136 *bl = container_of(follower, struct a5_ktd3136, follower);

	a5_ktd3136_disable(bl);
	return 0;
}

static const struct drm_panel_follower_funcs a5_ktd3136_panel_funcs = {
	.panel_prepared = a5_ktd3136_panel_prepared,
	.panel_unpreparing = a5_ktd3136_panel_unpreparing,
};

static int a5_ktd3136_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct a5_ktd3136 *bl;
	int ret;

	bl = devm_kzalloc(dev, sizeof(*bl), GFP_KERNEL);
	if (!bl)
		return -ENOMEM;

	bl->client = client;
	mutex_init(&bl->lock);
	bl->enable_gpio = devm_gpiod_get(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(bl->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(bl->enable_gpio),
				     "failed to get KTD3136 enable GPIO\n");

	i2c_set_clientdata(client, bl);

	bl->follower.funcs = &a5_ktd3136_panel_funcs;
	ret = devm_drm_panel_add_follower(dev, &bl->follower);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot follow incell panel power\n");

	return 0;
}

static const struct i2c_device_id a5_ktd3136_ids[] = {
	{ "oppo-a5-ktd3136" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, a5_ktd3136_ids);

static const struct of_device_id a5_ktd3136_of_match[] = {
	{ .compatible = "oppo,a5-ktd3136" },
	{ }
};
MODULE_DEVICE_TABLE(of, a5_ktd3136_of_match);

static struct i2c_driver a5_ktd3136_driver = {
	.probe = a5_ktd3136_probe,
	.id_table = a5_ktd3136_ids,
	.driver = {
		.name = "oppo-a5-ktd3136",
		.of_match_table = a5_ktd3136_of_match,
	},
};
module_i2c_driver(a5_ktd3136_driver);

MODULE_DESCRIPTION("OPPO A5 PBAM00 KTD3136 PWM backlight follower");
MODULE_LICENSE("GPL");
