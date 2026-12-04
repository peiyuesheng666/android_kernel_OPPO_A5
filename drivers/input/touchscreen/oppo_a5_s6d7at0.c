// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO A5 PBAM00 S6D7AT0 input support.
 * Protocol: A5 Samsung/S6D7AT0 OEM source and mainline s6sy761.c.
 * PBAM00 firmware reports AC:7A:70, application 0x20 on BLSP1 QUP3/0x48.
 * The incell panel owns the existing power/reset handoff. Do not cycle it
 * or update the controller's flash while taking over the input FIFO.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>

#include <drm/drm_panel.h>

#define A5_SENSE_ON             0x10
#define A5_SENSE_OFF            0x11
#define A5_INTEGRITY            0x21
#define A5_TOUCH_FUNCTION       0x30
#define A5_DEVICE_ID            0x52
#define A5_BOOT_STATUS          0x55
#define A5_READ_ONE             0x60
#define A5_READ_ALL             0x61
#define A5_CLEAR_FIFO           0x62
#define A5_EVENT_SIZE           8
#define A5_MAX_EVENTS           32
#define A5_MAX_CONTACTS         10
#define A5_TOUCH_ID             GENMASK(5, 2)
#define A5_TOUCH_STATE          GENMASK(7, 6)
#define A5_EVENT_ID             GENMASK(1, 0)

struct a5_touch {
	struct i2c_client *client;
	struct input_dev *input;
	struct drm_panel_follower follower;
	struct mutex state_lock;
	bool panel_ready, opened, irq_on, suspended;
	struct touchscreen_properties prop;
	u8 events[A5_MAX_EVENTS * A5_EVENT_SIZE];
};

static int a5_touch_read(struct a5_touch *ts, u8 reg, void *buf, u16 size)
{
	struct i2c_msg msgs[] = {
		{ .addr = ts->client->addr, .len = 1, .buf = &reg },
		{ .addr = ts->client->addr, .flags = I2C_M_RD,
		  .len = size, .buf = buf },
	};
	int ret = i2c_transfer(ts->client->adapter, msgs, ARRAY_SIZE(msgs));

	return ret == ARRAY_SIZE(msgs) ? 0 : (ret < 0 ? ret : -EIO);
}

static void a5_touch_release_all(struct a5_touch *ts)
{
	int i;

	for (i = 0; i < A5_MAX_CONTACTS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static int a5_touch_start(struct a5_touch *ts)
{
	int ret;

	ret = i2c_smbus_write_byte(ts->client, A5_CLEAR_FIFO);
	if (ret)
		return ret;

	return i2c_smbus_write_byte(ts->client, A5_SENSE_ON);
}

static void a5_touch_coordinate(struct a5_touch *ts, const u8 *e)
{
	unsigned int id = FIELD_GET(A5_TOUCH_ID, e[0]);
	unsigned int state = FIELD_GET(A5_TOUCH_STATE, e[0]);
	unsigned int x = (e[1] << 4) | (e[3] >> 4);
	unsigned int y = (e[2] << 4) | (e[3] & 0xf);

	if (!id || id > A5_MAX_CONTACTS || !state)
		return;

	if (state != 3 && (x > ts->prop.max_x || y > ts->prop.max_y))
		return;

	input_mt_slot(ts->input, id - 1);
	input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, state != 3);
	if (state == 3)
		return;

	touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
	input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, e[4]);
	input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, e[5]);
	input_report_abs(ts->input, ABS_MT_PRESSURE, max_t(u8, e[6] & 0x3f, 1));
}

static irqreturn_t a5_touch_irq(int irq, void *data)
{
	struct a5_touch *ts = data;
	unsigned int left, i;
	int ret;

	ret = a5_touch_read(ts, A5_READ_ONE, ts->events, A5_EVENT_SIZE);
	if (ret)
		goto read_error;
	if (!ts->events[0])
		return IRQ_HANDLED;

	left = ts->events[7] & 0x3f;
	if (left >= A5_MAX_EVENTS) {
		dev_warn_ratelimited(&ts->client->dev, "touch FIFO overflow\n");
		i2c_smbus_write_byte(ts->client, A5_CLEAR_FIFO);
		a5_touch_release_all(ts);
		return IRQ_HANDLED;
	}
	if (left) {
		ret = a5_touch_read(ts, A5_READ_ALL, ts->events + A5_EVENT_SIZE,
				    left * A5_EVENT_SIZE);
		if (ret)
			goto read_error;
	}

	for (i = 0; i <= left; i++) {
		const u8 *e = ts->events + i * A5_EVENT_SIZE;

		if (!(e[0] & A5_EVENT_ID)) {
			a5_touch_coordinate(ts, e);
		} else if ((e[0] & A5_EVENT_ID) == 1 &&
			   FIELD_GET(GENMASK(5, 2), e[0]) == 2 &&
			   e[1] == 0 && e[2] == 0x20) {
			/* OEM watchdog boot-complete event: restore sensing. */
			a5_touch_release_all(ts);
			ret = READ_ONCE(ts->opened) ? a5_touch_start(ts) : 0;
			if (ret)
				goto read_error;
			break;
		} else if ((e[0] & A5_EVENT_ID) == 1 &&
			   FIELD_GET(GENMASK(5, 2), e[0]) == 7 && e[1] == 1) {
			/* OEM event-queue-full status. */
			i2c_smbus_write_byte(ts->client, A5_CLEAR_FIFO);
			a5_touch_release_all(ts);
			break;
		}
	}
	/* FIFO packets are deltas: untouched slots remain active. */
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;

read_error:
	dev_err_ratelimited(&ts->client->dev, "touch FIFO read/start: %d\n", ret);
	i2c_smbus_write_byte(ts->client, A5_CLEAR_FIFO);
	a5_touch_release_all(ts);
	return IRQ_HANDLED;
}

/* Called only after the panel owns and completes the shared reset/power sequence. */
static int a5_touch_identify(struct a5_touch *ts)
{
	u8 id[3], boot, integrity, functions;
	int ret;

	ret = a5_touch_read(ts, A5_DEVICE_ID, id, sizeof(id));
	if (ret)
		return ret;
	if (id[0] != 0xac || id[1] != 0x7a || id[2] != 0x70)
		return -ENODEV;
	ret = a5_touch_read(ts, A5_BOOT_STATUS, &boot, 1);
	if (ret)
		return ret;
	ret = a5_touch_read(ts, A5_INTEGRITY, &integrity, 1);
	if (ret)
		return ret;
	if (boot != 0x20 || !(integrity & 0x80))
		return -EAGAIN;
	ret = a5_touch_read(ts, A5_TOUCH_FUNCTION, &functions, 1);
	if (ret)
		return ret;
	return i2c_smbus_write_byte_data(ts->client, A5_TOUCH_FUNCTION, functions | BIT(0));
}

static int a5_touch_panel_prepared(struct drm_panel_follower *follower)
{
	struct a5_touch *ts = container_of(follower, struct a5_touch, follower);
	int ret, attempt;

	mutex_lock(&ts->state_lock);
	/* The incell MCU may still finish booting after the shared reset. */
	for (attempt = 0; attempt < 10; attempt++) {
		ret = a5_touch_identify(ts);
		if (!ret || (ret != -EIO && ret != -EREMOTEIO &&
			     ret != -ENXIO && ret != -EAGAIN))
			break;
		msleep(20);
	}
	if (ret)
		goto out;
	ret = ts->opened && !ts->suspended ? a5_touch_start(ts) :
		i2c_smbus_write_byte(ts->client, A5_SENSE_OFF);
	if (ret)
		goto out;
	ts->panel_ready = true;
	if (!ts->suspended) {
		enable_irq(ts->client->irq);
		ts->irq_on = true;
	}
	dev_info(&ts->client->dev, "S6D7AT0 AC7A70 ready after panel reset, 10 slots\n");
out:
	mutex_unlock(&ts->state_lock);
	if (ret)
		dev_err(&ts->client->dev, "touch initialization after panel reset failed: %d\n", ret);
	return ret;
}

static int a5_touch_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct a5_touch *ts = container_of(follower, struct a5_touch, follower);

	mutex_lock(&ts->state_lock);
	if (ts->irq_on) {
		disable_irq(ts->client->irq);
		ts->irq_on = false;
	}
	if (ts->panel_ready && !ts->suspended)
		i2c_smbus_write_byte(ts->client, A5_SENSE_OFF);
	ts->panel_ready = false;
	a5_touch_release_all(ts);
	mutex_unlock(&ts->state_lock);
	return 0;
}

static const struct drm_panel_follower_funcs a5_touch_panel_funcs = {
	.panel_prepared = a5_touch_panel_prepared,
	.panel_unpreparing = a5_touch_panel_unpreparing,
};

static int a5_touch_open(struct input_dev *input)
{
	struct a5_touch *ts = input_get_drvdata(input);
	int ret = 0;

	mutex_lock(&ts->state_lock);
	if (ts->panel_ready && !ts->suspended)
		ret = a5_touch_start(ts);
	if (!ret)
		ts->opened = true;
	mutex_unlock(&ts->state_lock);
	return ret;
}

static void a5_touch_close(struct input_dev *input)
{
	struct a5_touch *ts = input_get_drvdata(input);

	mutex_lock(&ts->state_lock);
	ts->opened = false;
	if (ts->panel_ready && !ts->suspended)
		i2c_smbus_write_byte(ts->client, A5_SENSE_OFF);
	mutex_unlock(&ts->state_lock);
}

static int a5_touch_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct a5_touch *ts;
	int ret;

	if (!of_machine_is_compatible("oppo,pbam00"))
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C |
				    I2C_FUNC_SMBUS_BYTE |
				    I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;
	if (client->irq <= 0)
		return -EINVAL;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	i2c_set_clientdata(client, ts);

	mutex_init(&ts->state_lock);

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;
	ts->input->name = "PBAM00 S6D7AT0 touchscreen";
	ts->input->id.bustype = BUS_I2C;
	ts->input->open = a5_touch_open;
	ts->input->close = a5_touch_close;
	input_set_drvdata(ts->input, ts);
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, 719, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, 1519, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 63, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);
	ret = input_mt_init_slots(ts->input, A5_MAX_CONTACTS, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, a5_touch_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN, dev_name(dev), ts);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request touch IRQ\n");
	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ts->follower.funcs = &a5_touch_panel_funcs;
	ret = devm_drm_panel_add_follower(dev, &ts->follower);
	if (ret)
		return dev_err_probe(dev, ret, "cannot follow incell panel power\n");
	return 0;
}

static int a5_touch_suspend(struct device *dev)
{
	struct a5_touch *ts = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&ts->state_lock);
	if (ts->irq_on) {
		disable_irq(ts->client->irq);
		ts->irq_on = false;
	}
	if (ts->panel_ready)
		ret = i2c_smbus_write_byte(ts->client, A5_SENSE_OFF);
	if (ret && ts->panel_ready) {
		enable_irq(ts->client->irq);
		ts->irq_on = true;
	} else {
		ts->suspended = true;
		a5_touch_release_all(ts);
	}
	mutex_unlock(&ts->state_lock);
	return ret;
}

static int a5_touch_resume(struct device *dev)
{
	struct a5_touch *ts = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&ts->state_lock);
	if (ts->panel_ready && ts->opened)
		ret = a5_touch_start(ts);
	if (!ret) {
		ts->suspended = false;
		if (ts->panel_ready && !ts->irq_on) {
			enable_irq(ts->client->irq);
			ts->irq_on = true;
		}
	}
	mutex_unlock(&ts->state_lock);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(a5_touch_pm, a5_touch_suspend, a5_touch_resume);

static const struct of_device_id a5_touch_of_match[] = {
	{ .compatible = "oppo,pbam00-s6d7at0" },
	{ }
};
MODULE_DEVICE_TABLE(of, a5_touch_of_match);

static struct i2c_driver a5_touch_driver = {
	.driver = {
		.name = "oppo-a5-s6d7at0",
		.of_match_table = a5_touch_of_match,
		.pm = pm_sleep_ptr(&a5_touch_pm),
	},
	.probe = a5_touch_probe,
};
module_i2c_driver(a5_touch_driver);

MODULE_DESCRIPTION("OPPO A5 PBAM00 Samsung S6D7AT0 touchscreen");
MODULE_LICENSE("GPL");
