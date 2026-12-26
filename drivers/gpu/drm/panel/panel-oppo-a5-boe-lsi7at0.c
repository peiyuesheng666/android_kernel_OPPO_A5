// SPDX-License-Identifier: GPL-2.0-only
/* OPPO A5 PBAM00 BOE LSI7AT0 720p video-mode panel. */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <video/mipi_display.h>
#include <video/of_display_timing.h>
#include <video/videomode.h>

#define A5_CMD_HDR_LEN 7
#define A5_DTYPE_DCS_WRITE 0x05
#define A5_DTYPE_DCS_WRITE1 0x15
#define A5_DTYPE_DCS_LWRITE 0x39
#define A5_DTYPE_GEN_LWRITE 0x29

struct a5_panel_desc {
	u32 max_brightness;
	u32 dcs_max_brightness;
	unsigned int min_brightness;
	unsigned int dcs_scale_max;
	unsigned int dcs_shift;
};

struct a5_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct a5_panel_desc *desc;
	struct mutex backlight_lock;
	bool backlight_active;
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *reset_gpio;
	u32 reset_seq[12];
	unsigned int reset_seq_len;
	unsigned int init_delay_us;
	struct drm_display_mode mode;
};

static const struct a5_panel_desc a5_boe_lsi7at0_desc = {
	.max_brightness = 2047,
	.dcs_max_brightness = 0xfff0,
	.min_brightness = 20,
	.dcs_scale_max = 4095,
	.dcs_shift = 4,
};

static const struct a5_panel_desc a5_tianma_nt36525_desc = {
	.max_brightness = 2047,
	.dcs_max_brightness = 0x07ff,
	.min_brightness = 2,
	.dcs_scale_max = 2047,
	.dcs_shift = 0,
};

static inline struct a5_panel *to_a5_panel(struct drm_panel *panel)
{
	return container_of(panel, struct a5_panel, panel);
}

/* Preserve the legacy MDSS packet type when its payload is only two bytes. */
static ssize_t a5_panel_generic_long_write(struct mipi_dsi_device *dsi,
					  const void *payload, size_t size)
{
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_GENERIC_LONG_WRITE,
		.tx_buf = payload,
		.tx_len = size,
	};
	struct mipi_dsi_host *host = dsi->host;

	if (!host || !host->ops || !host->ops->transfer)
		return -ENOSYS;
	if (dsi->mode_flags & MIPI_DSI_MODE_LPM)
		msg.flags |= MIPI_DSI_MSG_USE_LPM;

	return host->ops->transfer(host, &msg);
}

/* Scale 0..max_brightness using each panel's verified 4.9/4.19 DCS wire format. */
static u16 a5_panel_brightness_code(const struct a5_panel_desc *desc,
				    unsigned int brightness)
{
	brightness = min(brightness, desc->max_brightness);
	if (brightness && brightness < desc->min_brightness)
		brightness = desc->min_brightness;
	return DIV_ROUND_CLOSEST(brightness * desc->dcs_scale_max,
				 desc->max_brightness) << desc->dcs_shift;
}

static int a5_panel_update_backlight(struct backlight_device *backlight)
{
	struct a5_panel *ctx = bl_get_data(backlight);
	u16 code = a5_panel_brightness_code(ctx->desc,
					    backlight_get_brightness(backlight));
	u8 command[] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, code >> 8, code & 0xff };
	ssize_t ret = 0;

	mutex_lock(&ctx->backlight_lock);
	/* DRM reapplies the saved level after enable; never access a powered-off DSI. */
	if (ctx->backlight_active)
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, command, sizeof(command));
	mutex_unlock(&ctx->backlight_lock);
	return ret < 0 ? ret : 0;
}

static const struct backlight_ops a5_panel_backlight_ops = {
	.update_status = a5_panel_update_backlight,
};

static int a5_panel_reset(struct a5_panel *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->reset_seq_len; i += 2) {
		gpiod_set_value_cansleep(ctx->reset_gpio, ctx->reset_seq[i]);
		if (ctx->reset_seq[i + 1])
			msleep(ctx->reset_seq[i + 1]);
	}
	return 0;
}

/* Translate the 4.19 MDSS packet stream into upstream MIPI-DSI helpers. */
static int a5_panel_send_cmds(struct a5_panel *ctx, const char *property)
{
	struct device *dev = ctx->panel.dev;
	const u8 *data;
	int length, offset = 0;

	data = of_get_property(dev->of_node, property, &length);
	if (!data)
		return -EINVAL;

	while (offset < length) {
		const u8 *packet;
		u16 payload_len;
		ssize_t ret;
		u8 dtype, wait_ms;

		if (length - offset < A5_CMD_HDR_LEN)
			return -EINVAL;
		packet = data + offset;
		dtype = packet[0];
		wait_ms = packet[4];
		payload_len = ((u16)packet[5] << 8) | packet[6];
		if (payload_len > length - offset - A5_CMD_HDR_LEN)
			return -EINVAL;

		switch (dtype) {
		case A5_DTYPE_GEN_LWRITE:
			ret = a5_panel_generic_long_write(ctx->dsi,
						   packet + A5_CMD_HDR_LEN, payload_len);
			break;
		case A5_DTYPE_DCS_LWRITE:
			ret = mipi_dsi_dcs_write_buffer(ctx->dsi,
						packet + A5_CMD_HDR_LEN, payload_len);
			break;
		case A5_DTYPE_DCS_WRITE1:
			if (payload_len < 2)
				return -EINVAL;
			ret = mipi_dsi_dcs_write(ctx->dsi,
						packet[A5_CMD_HDR_LEN],
						packet + A5_CMD_HDR_LEN + 1, 1);
			break;
		case A5_DTYPE_DCS_WRITE:
			if (!payload_len)
				return -EINVAL;
			ret = mipi_dsi_dcs_write(ctx->dsi,
						packet[A5_CMD_HDR_LEN], NULL, 0);
			break;
		default:
			dev_err(dev, "unsupported A5 DSI packet type 0x%02x\n", dtype);
			return -EINVAL;
		}
		if (ret < 0) {
			dev_err(dev, "%s offset %d opcode %#x transfer failed: %zd\n",
				property, offset, packet[A5_CMD_HDR_LEN], ret);
			return ret;
		}
		if (wait_ms)
			msleep(wait_ms);
		offset += A5_CMD_HDR_LEN + payload_len;
	}

	return 0;
}

static int a5_panel_prepare(struct drm_panel *panel)
{
	struct a5_panel *ctx = to_a5_panel(panel);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret) {
		dev_err(ctx->panel.dev, "panel bias enable failed: %d\n", ret);
		return ret;
	}
	ret = a5_panel_reset(ctx);
	if (ret)
		goto disable_regulators;
	if (ctx->init_delay_us)
		usleep_range(ctx->init_delay_us,
			     ctx->init_delay_us + min(ctx->init_delay_us / 10, 10000U));
	ret = a5_panel_send_cmds(ctx, "oppo,dsi-on-command");
	if (!ret) {
		dev_info(ctx->panel.dev, "panel initialization commands transferred\n");
		return 0;
	}
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
disable_regulators:
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	return ret;
}

static int a5_panel_unprepare(struct drm_panel *panel)
{
	struct a5_panel *ctx = to_a5_panel(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	return regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
}

static int a5_panel_enable(struct drm_panel *panel)
{
	struct a5_panel *ctx = to_a5_panel(panel);

	mutex_lock(&ctx->backlight_lock);
	ctx->backlight_active = true;
	mutex_unlock(&ctx->backlight_lock);
	return 0;
}

static int a5_panel_disable(struct drm_panel *panel)
{
	struct a5_panel *ctx = to_a5_panel(panel);
	int ret;

	mutex_lock(&ctx->backlight_lock);
	ctx->backlight_active = false;
	ret = a5_panel_send_cmds(ctx, "oppo,dsi-off-command");
	mutex_unlock(&ctx->backlight_lock);
	return ret;
}

static int a5_panel_get_modes(struct drm_panel *panel,
				      struct drm_connector *connector)
{
	struct a5_panel *ctx = to_a5_panel(panel);
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &ctx->mode);
	if (!mode)
		return -ENOMEM;
	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);
	connector->display_info.width_mm = ctx->mode.width_mm;
	connector->display_info.height_mm = ctx->mode.height_mm;
	return 1;
}

static const struct drm_panel_funcs a5_panel_funcs = {
	.prepare = a5_panel_prepare,
	.unprepare = a5_panel_unprepare,
	.enable = a5_panel_enable,
	.disable = a5_panel_disable,
	.get_modes = a5_panel_get_modes,
};

static int a5_panel_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct a5_panel *ctx;
	struct display_timing timing;
	struct device_node *timings_np;
	struct videomode vm;
	u32 width_mm = 0, height_mm = 0;
	u32 max_brightness, dcs_max_brightness;
	struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 2047,
		.brightness = 2047,
	};
	int count, ret;

	ctx = devm_drm_panel_alloc(dev, struct a5_panel, panel,
				  &a5_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = of_device_get_match_data(dev);
	if (!ctx->desc)
		return -ENODEV;
	bl_props.max_brightness = ctx->desc->max_brightness;
	bl_props.brightness = ctx->desc->max_brightness;

	mutex_init(&ctx->backlight_lock);
	ctx->supplies[0].supply = "lab";
	ctx->supplies[1].supply = "ibb";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
					      ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get panel bias rails\n");
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get panel reset GPIO\n");

	count = of_property_count_elems_of_size(dev->of_node,
						"oppo,reset-sequence", sizeof(u32));
	if (count < 0) {
		ctx->reset_seq[0] = 0;
		ctx->reset_seq[1] = 15;
		ctx->reset_seq[2] = 1;
		ctx->reset_seq[3] = 5;
		ctx->reset_seq[4] = 0;
		ctx->reset_seq[5] = 15;
		ctx->reset_seq_len = 6;
	} else {
		if (!count || (count & 1) || (unsigned int)count > ARRAY_SIZE(ctx->reset_seq))
			return -EINVAL;
		ret = of_property_read_u32_array(dev->of_node,
						"oppo,reset-sequence", ctx->reset_seq, count);
		if (ret)
			return ret;
		ctx->reset_seq_len = count;
	}

	of_property_read_u32(dev->of_node, "oppo,init-delay-us",
				     &ctx->init_delay_us);
	timings_np = of_get_child_by_name(dev->of_node, "display-timings");
	if (!timings_np)
		return -ENOENT;
	ret = of_get_display_timing(timings_np, "timing0", &timing);
	of_node_put(timings_np);
	if (ret)
		return ret;
	videomode_from_timing(&timing, &vm);
	drm_display_mode_from_videomode(&vm, &ctx->mode);
	of_property_read_u32(dev->of_node, "width-mm", &width_mm);
	of_property_read_u32(dev->of_node, "height-mm", &height_mm);
	ctx->mode.width_mm = width_mm;
	ctx->mode.height_mm = height_mm;

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);
	dsi->lanes = 3;
	dsi->format = MIPI_DSI_FMT_RGB888;
	/* Match 4.19 qcom,mdss-dsi-h-sync-pulse = <1> (HSA/HE pulses). */
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_VIDEO_HSE | MIPI_DSI_MODE_LPM;
	/* PBAM00 panels use DCS brightness, not guessed LM3697 channels. */
	if (of_find_property(dev->of_node, "backlight", NULL)) {
		ret = drm_panel_of_backlight(&ctx->panel);
		if (ret)
			return dev_err_probe(dev, ret, "failed to get panel backlight\n");
	} else {
		ret = of_property_read_u32(dev->of_node, "oppo,max-brightness",
					 &max_brightness);
		ret |= of_property_read_u32(dev->of_node, "oppo,dcs-max-brightness",
					  &dcs_max_brightness);
		if (ret || max_brightness != ctx->desc->max_brightness ||
		    dcs_max_brightness != ctx->desc->dcs_max_brightness)
			return dev_err_probe(dev, -EINVAL, "unsupported A5 brightness scale\n");
		ctx->panel.backlight = devm_backlight_device_register(dev,
				"panel0-backlight", dev, ctx, &a5_panel_backlight_ops, &bl_props);
		if (IS_ERR(ctx->panel.backlight))
			return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
					     "failed to register DCS backlight\n");
	}

	/* The MSM DSI host must be powered for the init writes in prepare(). */
	ctx->panel.prepare_prev_first = true;
	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "failed to attach panel\n");
	}
	return 0;
}

static void a5_panel_remove(struct mipi_dsi_device *dsi)
{
	struct a5_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id a5_panel_of_match[] = {
	{ .compatible = "oppo,a5-boe-lsi7at0", .data = &a5_boe_lsi7at0_desc },
	{ .compatible = "oppo,a5-tianma-nt36525", .data = &a5_tianma_nt36525_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, a5_panel_of_match);

static struct mipi_dsi_driver a5_panel_driver = {
	.probe = a5_panel_probe,
	.remove = a5_panel_remove,
	.driver = {
		.name = "panel-oppo-a5-boe-lsi7at0",
		.of_match_table = a5_panel_of_match,
	},
};
module_mipi_dsi_driver(a5_panel_driver);

MODULE_DESCRIPTION("OPPO A5 BOE LSI7AT0 MIPI-DSI panel");
MODULE_LICENSE("GPL");
