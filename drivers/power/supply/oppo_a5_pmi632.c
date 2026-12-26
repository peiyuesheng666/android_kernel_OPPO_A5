// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO PBAM00 PMI632 QGauge and charger telemetry.
 * Register conversions, thermal calibration and battery curves follow the
 * A5 4.19 QG/SMB5 drivers (2018-2021 The Linux Foundation).
 * Also informed by Marc Lainez and Val Packett's QGauge RFC v2 (2026-11-12),
 * Message-ID: 20261112170841.2189322-3-val@packett.cool.
 * Scope is deliberately the measured A5 board, not a replacement for generic
 * Qualcomm PMIC bindings. Charger limits/JEITA/PBS programming is preserved.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "oppo_a5_therm.h"

#define QG_STATUS1 0x08
#define QG_STATUS2 0x09
#define QG_HOLD 0x41
#define QG_BURST_HOLD 0x42
#define QG_S2_CFG 0x51
#define QG_S2_PERIOD 0x52
#define QG_PON_OCV 0x70
#define QG_GOOD_OCV 0x74
#define QG_LAST_SLEEP_OCV 0xcc
#define QG_V_FIFO 0x90
#define QG_I_FIFO 0xa0
#define QG_LAST_V 0xc0
#define QG_LAST_I 0xc6
#define SDAM 0xb100
#define UA_MS_PER_UAH 3600000LL

struct a5_profile {
	const char *name;
	u32 id_ohm, full_uah;
	int cols, rows;
	u32 *temp, *soc, *ocv;
};

struct a5_qg {
	struct device *dev;
	struct regmap *map;
	u32 base;
	struct mutex lock;
	struct iio_channel *therm, *id, *usb_v;
	struct power_supply *battery, *usb;
	struct delayed_work poll;
	struct a5_profile profile;
	int sense_scale;
	bool present, online, plugged, seeded, fifo_started;
	int voltage, ibat_ua, temperature, usb_voltage, id_uv;
	int status, health, capacity, learned_uah, cycles;
	int sample_error;
	u32 ocv_uv, raw_state, raw_health, raw_usb, raw_path;
	s64 charge_uams;
	u64 fifo_batches, fifo_ms, ocv_updates;
};

static int a5_read16(struct a5_qg *qg, u32 address, u16 *value)
{
	__le16 raw;
	int ret = regmap_bulk_read(qg->map, address, &raw, sizeof(raw));

	if (!ret)
		*value = le16_to_cpu(raw);
	return ret;
}

static int a5_voltage(u16 raw)
{
	return div_u64(194637ULL * raw, 1000);
}

static int a5_current(struct a5_qg *qg, u16 raw)
{
	/* Hardware +discharge, power_supply +charge. */
	return -div_s64((s64)qg->sense_scale * (s16)raw, 1000);
}

static int a5_temperature(int uv, int *out)
{
	int i, mv = DIV_ROUND_CLOSEST(uv, 1000);

	if (mv > a5_therm_table[0].mv ||
	    mv < a5_therm_table[ARRAY_SIZE(a5_therm_table) - 1].mv)
		return -ERANGE;
	for (i = 1; i < ARRAY_SIZE(a5_therm_table); i++) {
		int x0 = a5_therm_table[i - 1].mv;
		int x1 = a5_therm_table[i].mv;

		if (mv >= x1) {
			*out = a5_therm_table[i - 1].decic +
			       (x0 - mv) * (a5_therm_table[i].decic -
					  a5_therm_table[i - 1].decic) / (x0 - x1);
			return 0;
		}
	}
	return -ERANGE;
}

static int a5_soc_at_temp(struct a5_profile *p, int col, int uv)
{
	int i;

	if (uv >= p->ocv[col])
		return p->soc[0];
	for (i = 1; i < p->rows; i++) {
		int high = p->ocv[(i - 1) * p->cols + col];
		int low = p->ocv[i * p->cols + col];

		if (uv >= low && high > low)
			return p->soc[i] + div_s64((s64)(uv - low) *
				 (p->soc[i - 1] - p->soc[i]), high - low);
	}
	return p->soc[p->rows - 1];
}

static int a5_soc_from_ocv(struct a5_qg *qg, int uv)
{
	struct a5_profile *p = &qg->profile;
	int i, low, high, temp = qg->temperature;

	if (!p->rows || uv < 2500000 || uv > 4700000)
		return -ENODATA;
	if (temp <= (int)p->temp[0] * 10)
		return a5_soc_at_temp(p, 0, uv);
	for (i = 1; i < p->cols; i++) {
		if (temp <= (int)p->temp[i] * 10) {
			low = a5_soc_at_temp(p, i - 1, uv);
			high = a5_soc_at_temp(p, i, uv);
			return low + (high - low) * (temp - (int)p->temp[i - 1] * 10) /
				((int)(p->temp[i] - p->temp[i - 1]) * 10);
		}
	}
	return a5_soc_at_temp(p, p->cols - 1, uv);
}

static s64 a5_full_uams(struct a5_qg *qg)
{
	return (s64)(qg->learned_uah > 0 ? qg->learned_uah :
		     qg->profile.full_uah) * UA_MS_PER_UAH;
}

static void a5_update_capacity(struct a5_qg *qg)
{
	s64 full = a5_full_uams(qg);

	qg->charge_uams = clamp_t(s64, qg->charge_uams, 0, full);
	/* uA*ms full scale exceeds 32 bits: div_s64 truncates its divisor. */
	qg->capacity = div64_s64(qg->charge_uams * 100 + full / 2, full);
}

static int a5_fifo_restart(struct a5_qg *qg)
{
	int ret;

	ret = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), 0);
	if (!ret)
		ret = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), BIT(0));
	if (ret)
		return ret;
	return regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), 0);
}

static int a5_fifo_configure(struct a5_qg *qg)
{
	u32 length, count, interval, sleep;
	struct device_node *np = qg->dev->of_node;
	int ret, release;

	ret = of_property_read_u32(np, "oppo,fifo-length", &length);
	ret |= of_property_read_u32(np, "oppo,sample-count", &count);
	ret |= of_property_read_u32(np, "oppo,sample-interval-ms", &interval);
	ret |= of_property_read_u32(np, "oppo,sleep-entry-fifo-length", &sleep);
	if (ret || length < 1 || length > 8 || count < 2 || count > 256 ||
	    !is_power_of_2(count) || interval < 10 || interval > 2550 ||
	    interval % 10 || sleep < 1 || sleep > length)
		return -EINVAL;
	ret = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), 0);
	if (!ret)
		ret = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), BIT(0));
	if (ret)
		return ret;
	/* A5 4.19 normal S2/S3 sampling; no charger limit or JEITA writes. */
	ret = regmap_update_bits(qg->map, qg->base + QG_S2_CFG, GENMASK(5, 0),
				((length - 1) << 3) | (ilog2(count) - 1));
	if (!ret)
		ret = regmap_write(qg->map, qg->base + QG_S2_PERIOD, interval / 10);
	if (!ret)
		ret = regmap_update_bits(qg->map, qg->base + 0x5d, GENMASK(2, 0), sleep - 1);
	release = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), 0);
	if (ret || release)
		return ret ?: release;
	dev_info(qg->dev, "QGauge S2: %u FIFO * %u samples * %ums = %ums\n",
		 length, count, interval, length * count * interval);
	return 0;
}

static int a5_seed(struct a5_qg *qg, u16 raw)
{
	int ret, soc = a5_soc_from_ocv(qg, a5_voltage(raw));

	if (raw == 0x8000 || soc < 0 || !qg->present)
		return -ENODATA;
	/* Start a complete FIFO epoch at the new OCV anchor. */
	ret = a5_fifo_restart(qg);
	if (ret)
		return ret;
	qg->ocv_uv = a5_voltage(raw);
	qg->charge_uams = div_s64(a5_full_uams(qg) * soc, 10000);
	qg->seeded = true;
	/* The next full batch now contains only samples after this anchor. */
	qg->fifo_started = true;
	qg->ocv_updates++;
	return 0;
}

static int a5_refresh_locked(struct a5_qg *qg)
{
	u32 state, health, usb, path, present, sticky;
	u16 v, i, ocv;
	int ret, temp_uv, usb_uv;

	ret = iio_read_channel_processed(qg->therm, &temp_uv);
	if (ret < 0)
		return ret;
	ret = a5_temperature(temp_uv, &qg->temperature);
	if (ret)
		return ret;
	ret = a5_read16(qg, qg->base + QG_LAST_V, &v);
	if (ret)
		return ret;
	ret = regmap_update_bits(qg->map, qg->base + QG_BURST_HOLD, BIT(0), BIT(0));
	if (ret)
		return ret;
	ret = a5_read16(qg, qg->base + QG_LAST_I, &i);
	regmap_update_bits(qg->map, qg->base + QG_BURST_HOLD, BIT(0), 0);
	if (ret)
		return ret;
	if (v == 0x8000 || i == 0x8000)
		return -ENODATA;
	ret = regmap_read(qg->map, qg->base + QG_STATUS1, &present);
	if (ret)
		return ret;
	ret = regmap_read(qg->map, 0x1006, &state);
	if (ret)
		return ret;
	ret = regmap_read(qg->map, 0x100d, &health);
	if (ret)
		return ret;
	ret = regmap_read(qg->map, 0x1310, &usb);
	if (ret)
		return ret;
	ret = regmap_read(qg->map, 0x110b, &path);
	if (ret)
		return ret;
	qg->voltage = a5_voltage(v);
	qg->ibat_ua = a5_current(qg, i);
	qg->present = !!(present & BIT(0));
	qg->plugged = !!(usb & BIT(4));
	qg->online = !!(path & BIT(4)) && !!(path & BIT(0));
	qg->raw_state = state;
	qg->raw_health = health;
	qg->raw_usb = usb;
	qg->raw_path = path;
	if (!qg->present) {
		qg->seeded = false;
		qg->fifo_started = false;
		qg->status = POWER_SUPPLY_STATUS_UNKNOWN;
	} else if (!qg->plugged) {
		qg->status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else {
		switch (state & GENMASK(2, 0)) {
		case 1: case 2: case 3: case 4:
			qg->status = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case 5:
			qg->status = POWER_SUPPLY_STATUS_FULL;
			break;
		default:
			qg->status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
	}
	qg->health = POWER_SUPPLY_HEALTH_GOOD;
	if (!qg->present)
		qg->health = POWER_SUPPLY_HEALTH_UNKNOWN;
	else if ((health & BIT(2)) || qg->temperature < 0)
		qg->health = POWER_SUPPLY_HEALTH_COLD;
	else if ((health & BIT(3)) || qg->temperature >= 530)
		qg->health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if ((health & BIT(4)) || qg->temperature < 50)
		qg->health = POWER_SUPPLY_HEALTH_COOL;
	else if ((health & BIT(5)) || qg->temperature >= 450)
		qg->health = POWER_SUPPLY_HEALTH_WARM;
	else if (qg->voltage > 4500000)
		qg->health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	if (!iio_read_channel_processed(qg->usb_v, &usb_uv))
		qg->usb_voltage = usb_uv;
	/* Re-anchor to an actual hardware sleep OCV, never to loaded VBAT. */
	ret = regmap_read(qg->map, qg->base + QG_STATUS2, &sticky);
	if (!ret && (sticky & BIT(1))) {
		ret = a5_read16(qg, qg->base + QG_GOOD_OCV, &ocv);
		if (!ret) {
			ret = a5_seed(qg, ocv);
			if (ret && ret != -ENODATA)
				return ret;
			if (!ret)
				regmap_write(qg->map, qg->base + QG_STATUS2, 0);
		}
	}
	if (!qg->seeded && !a5_read16(qg, qg->base + QG_PON_OCV, &ocv)) {
		u16 sleep_ocv, pbs_ocv;
		u32 valid;

		/* PMI632 PON workaround from the board's 4.19 QG driver. */
		if (!a5_read16(qg, qg->base + QG_LAST_SLEEP_OCV, &sleep_ocv)) {
			if (sleep_ocv != 0x8000) {
				if (sleep_ocv > ocv)
					ocv = sleep_ocv;
			} else if (!a5_read16(qg, SDAM + 0xbc, &pbs_ocv) &&
				   !regmap_read(qg->map, SDAM + 0x46, &valid) &&
				   pbs_ocv != 0x8000 && pbs_ocv > ocv &&
				   (valid || a5_voltage(pbs_ocv) - a5_voltage(ocv) <= 20000)) {
				ocv = pbs_ocv;
			}
		}
		ret = a5_seed(qg, ocv);
		if (ret && ret != -ENODATA)
			return ret;
	}
	if (qg->seeded)
		a5_update_capacity(qg);
	return 0;
}

static void a5_poll(struct work_struct *work)
{
	struct a5_qg *qg = container_of(to_delayed_work(work), struct a5_qg, poll);

	mutex_lock(&qg->lock);
	qg->sample_error = a5_refresh_locked(qg);
	mutex_unlock(&qg->lock);
	power_supply_changed(qg->battery);
	power_supply_changed(qg->usb);
	schedule_delayed_work(&qg->poll, msecs_to_jiffies(5000));
}

static void a5_integrate_fifo(struct a5_qg *qg, s64 sum, int n, int count, int period)
{
	qg->charge_uams += sum * count * period * 10;
	qg->fifo_ms += (u64)n * count * period * 10;
	qg->fifo_batches++;
}

static irqreturn_t a5_fifo_irq(int irq, void *data)
{
	struct a5_qg *qg = data;
	u32 cfg, period;
	u16 raw, vraw;
	int ret, n, j, sample_count;
	s64 sum = 0;

	mutex_lock(&qg->lock);
	/* Latch FIFO with the documented 0 -> 1 sequence. */
	ret = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), 0);
	if (ret)
		goto out;
	ret = regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), BIT(0));
	if (ret)
		goto release;
	ret = regmap_read(qg->map, qg->base + QG_S2_CFG, &cfg);
	if (ret)
		goto release;
	ret = regmap_read(qg->map, qg->base + QG_S2_PERIOD, &period);
	if (ret)
		goto release;
	n = FIELD_GET(GENMASK(5, 3), cfg) + 1;
	sample_count = 1 << ((cfg & 7) + 1);
	for (j = 0; j < n; j++) {
		ret = a5_read16(qg, qg->base + QG_V_FIFO + j * 2, &vraw);
		if (ret || vraw == 0x8000)
			goto release;
		ret = a5_read16(qg, qg->base + QG_I_FIFO + j * 2, &raw);
		if (ret || raw == 0x8000)
			goto release;
		sum += a5_current(qg, raw);
	}
	/* Only complete batches from the current OCV epoch are integrated. */
	if (qg->seeded && qg->fifo_started && period) {
		a5_integrate_fifo(qg, sum, n, sample_count, period);
	}
	qg->fifo_started = true;
release:
	regmap_update_bits(qg->map, qg->base + QG_HOLD, BIT(0), 0);
out:
	mutex_unlock(&qg->lock);
	mod_delayed_work(system_wq, &qg->poll, 0);
	return IRQ_HANDLED;
}

static irqreturn_t a5_state_irq(int irq, void *data)
{
	struct a5_qg *qg = data;

	mod_delayed_work(system_wq, &qg->poll, 0);
	return IRQ_HANDLED;
}

static enum power_supply_property a5_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH, POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV, POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CYCLE_COUNT, POWER_SUPPLY_PROP_MODEL_NAME,
};

static int a5_charge_type(const struct a5_qg *qg)
{
	if (!qg->present)
		return POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;
	if (!qg->plugged)
		return POWER_SUPPLY_CHARGE_TYPE_NONE;
	switch (qg->raw_state & GENMASK(2, 0)) {
	case 1:
	case 2:
		return POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	case 3:
		return POWER_SUPPLY_CHARGE_TYPE_FAST;
	case 4:
		return POWER_SUPPLY_CHARGE_TYPE_STANDARD;
	default:
		return POWER_SUPPLY_CHARGE_TYPE_NONE;
	}
}

static int a5_battery_get(struct power_supply *psy, enum power_supply_property p,
			  union power_supply_propval *v)
{
	struct a5_qg *qg = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&qg->lock);
	if (qg->sample_error && p != POWER_SUPPLY_PROP_MODEL_NAME) {
		ret = qg->sample_error;
		goto out;
	}
	switch (p) {
	case POWER_SUPPLY_PROP_PRESENT: v->intval = qg->present; break;
	case POWER_SUPPLY_PROP_STATUS: v->intval = qg->status; break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE: v->intval = a5_charge_type(qg); break;
	case POWER_SUPPLY_PROP_HEALTH: v->intval = qg->health; break;
	case POWER_SUPPLY_PROP_TECHNOLOGY: v->intval = POWER_SUPPLY_TECHNOLOGY_LION; break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: v->intval = qg->voltage; break;
	case POWER_SUPPLY_PROP_CURRENT_NOW: v->intval = qg->ibat_ua; break;
	case POWER_SUPPLY_PROP_TEMP: v->intval = qg->temperature; break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		if (!qg->seeded) ret = -ENODATA;
		else v->intval = qg->ocv_uv;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!qg->seeded) ret = -ENODATA;
		else v->intval = qg->capacity;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		if (!qg->seeded) ret = -ENODATA;
		else v->intval = div_s64(qg->charge_uams, UA_MS_PER_UAH);
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (qg->learned_uah <= 0) ret = -ENODATA;
		else v->intval = qg->learned_uah;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (!qg->profile.rows) ret = -ENODATA;
		else v->intval = qg->profile.full_uah;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		if (qg->cycles < 0) ret = -ENODATA;
		else v->intval = qg->cycles;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		v->strval = qg->profile.name ?: "PBAM00 unidentified battery";
		break;
	default: ret = -EINVAL;
	}
out:
	mutex_unlock(&qg->lock);
	return ret;
}

static enum power_supply_property a5_usb_props[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static int a5_usb_get(struct power_supply *psy, enum power_supply_property p,
		      union power_supply_propval *v)
{
	struct a5_qg *qg = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&qg->lock);
	if (qg->sample_error) {
		ret = qg->sample_error;
		goto out;
	}
	switch (p) {
	case POWER_SUPPLY_PROP_PRESENT: v->intval = qg->plugged; break;
	case POWER_SUPPLY_PROP_ONLINE: v->intval = qg->online; break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: v->intval = qg->usb_voltage; break;
	default: ret = -EINVAL;
	}
out:
	mutex_unlock(&qg->lock);
	return ret;
}

static const struct power_supply_desc a5_battery_desc = {
	.name = "battery", .type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = a5_battery_props, .num_properties = ARRAY_SIZE(a5_battery_props),
	.get_property = a5_battery_get,
};
static const struct power_supply_desc a5_usb_desc = {
	.name = "usb", .type = POWER_SUPPLY_TYPE_USB,
	.properties = a5_usb_props, .num_properties = ARRAY_SIZE(a5_usb_props),
	.get_property = a5_usb_get,
};

static int a5_read_array(struct device *dev, struct device_node *node,
			 const char *name, u32 **values)
{
	int count = of_property_count_u32_elems(node, name);
	int ret;

	if (count <= 0 || count > 1024)
		return -EINVAL;
	*values = devm_kcalloc(dev, count, sizeof(**values), GFP_KERNEL);
	if (!*values)
		return -ENOMEM;
	ret = of_property_read_u32_array(node, name, *values, count);
	return ret ?: count;
}

static int a5_choose_profile(struct a5_qg *qg)
{
	struct device_node *node, *best = NULL;
	struct a5_profile *p = &qg->profile;
	u32 measured, id, best_delta = U32_MAX;
	int ret, j, i;

	ret = iio_read_channel_processed(qg->id, &qg->id_uv);
	if (ret < 0)
		return ret;
	if (qg->id_uv <= 0 || qg->id_uv >= 1875000)
		return -ENODATA;
	measured = div_u64(100000ULL * qg->id_uv, 1875000 - qg->id_uv);
	for (i = 0; ; i++) {
		node = of_parse_phandle(qg->dev->of_node, "oppo,battery-profiles", i);
		if (!node)
			break;
		if (!of_property_read_u32(node, "oppo,battery-id-ohms", &id) && id &&
		    abs((int)measured - (int)id) * 100 <= id * 19 &&
		    abs((int)measured - (int)id) < best_delta) {
			of_node_put(best);
			best = of_node_get(node);
			best_delta = abs((int)measured - (int)id);
		}
		of_node_put(node);
	}
	if (!best)
		return dev_err_probe(qg->dev, -ENODATA, "Unknown battery ID %u ohm\n", measured);
	ret = of_property_read_string(best, "oppo,model", &p->name);
	ret |= of_property_read_u32(best, "oppo,battery-id-ohms", &p->id_ohm);
	ret |= of_property_read_u32(best, "charge-full-design-microamp-hours", &p->full_uah);
	if (ret || p->full_uah < 1000000 || p->full_uah > 6000000)
		goto invalid;
	p->cols = a5_read_array(qg->dev, best, "oppo,temperature-celsius", &p->temp);
	p->rows = a5_read_array(qg->dev, best, "oppo,soc-basis-points", &p->soc);
	ret = a5_read_array(qg->dev, best, "oppo,ocv-microvolt", &p->ocv);
	if (p->cols < 2 || p->rows < 2 || ret != p->cols * p->rows)
		goto invalid;
	for (j = 1; j < p->cols; j++)
		if ((int)p->temp[j] <= (int)p->temp[j - 1])
			goto invalid;
	for (j = 0; j < p->rows; j++) {
		if (p->soc[j] > 10000 || (j && p->soc[j] >= p->soc[j - 1]))
			goto invalid;
		for (i = 0; i < p->cols; i++)
			if (p->ocv[j * p->cols + i] < 2500000 ||
			    p->ocv[j * p->cols + i] > 4700000 ||
			    (j && p->ocv[j * p->cols + i] >=
				  p->ocv[(j - 1) * p->cols + i]))
				goto invalid;
	}
	of_node_put(best);
	dev_info(qg->dev, "%s selected: measured %u ohm (%duV), design %uuAh\n",
		 p->name, measured, qg->id_uv, p->full_uah);
	return 0;
invalid:
	of_node_put(best);
	return -EINVAL;
}

static ssize_t a5_power_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a5_qg *qg = dev_get_drvdata(dev);
	u8 raw[16] = {};
	ssize_t n;

	mutex_lock(&qg->lock);
	regmap_bulk_read(qg->map, SDAM + 0x46, raw, sizeof(raw));
	n = sysfs_emit(buf, "source=PMI632-QG+ADC5-30k-A5-LUT model=%s id_uv=%d "
		"vbat_uv=%d ibat_ua=%d temp_decic=%d capacity=%d seeded=%u "
		"ocv_uv=%u ocv_updates=%llu fifo_batches=%llu fifo_ms=%llu "
		"charge_uams=%lld error=%d charger=%02x therm=%02x usb=%02x path=%02x "
		"sdam=%*ph\n", qg->profile.name, qg->id_uv, qg->voltage,
		qg->ibat_ua, qg->temperature, qg->capacity, qg->seeded, qg->ocv_uv,
		qg->ocv_updates, qg->fifo_batches, qg->fifo_ms, qg->charge_uams,
		qg->sample_error, qg->raw_state, qg->raw_health, qg->raw_usb, qg->raw_path,
		(int)sizeof(raw), raw);
	mutex_unlock(&qg->lock);
	return n;
}
static DEVICE_ATTR_RO(a5_power_state);
static struct attribute *a5_power_attrs[] = { &dev_attr_a5_power_state.attr, NULL };
static const struct attribute_group a5_power_group = { .attrs = a5_power_attrs };

static void a5_cancel_poll(void *data)
{
	struct a5_qg *qg = data;

	cancel_delayed_work_sync(&qg->poll);
}

static int a5_qg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct a5_qg *qg;
	u32 type, subtype, valid;
	u16 learned, buckets[8];
	int ret, irq, i, sum = 0;
	static const char * const names[] = { "fifo-done", "good-ocv", "batt-missing" };

	qg = devm_kzalloc(dev, sizeof(*qg), GFP_KERNEL);
	if (!qg)
		return -ENOMEM;
	qg->dev = dev;
	qg->cycles = -1;
	qg->learned_uah = -1;
	mutex_init(&qg->lock);
	INIT_DELAYED_WORK(&qg->poll, a5_poll);
	qg->map = dev_get_regmap(dev->parent, NULL);
	if (!qg->map)
		return -EPROBE_DEFER;
	ret = of_property_read_u32(dev->of_node, "reg", &qg->base);
	if (ret)
		return ret;
	ret = regmap_read(qg->map, qg->base + 4, &type);
	ret |= regmap_read(qg->map, qg->base + 5, &subtype);
	if (ret || type != 0x0d || (subtype != 3 && subtype != 4))
		return dev_err_probe(dev, ret ?: -ENODEV, "Unexpected QG type/subtype\n");
	qg->sense_scale = subtype == 3 ? 152588 : 305176;
	qg->therm = devm_iio_channel_get(dev, "batt-therm");
	if (IS_ERR(qg->therm))
		return dev_err_probe(dev, PTR_ERR(qg->therm), "batt-therm ADC unavailable\n");
	qg->id = devm_iio_channel_get(dev, "batt-id");
	if (IS_ERR(qg->id))
		return dev_err_probe(dev, PTR_ERR(qg->id), "battery ID ADC unavailable\n");
	qg->usb_v = devm_iio_channel_get(dev, "usb-in-voltage");
	if (IS_ERR(qg->usb_v))
		return dev_err_probe(dev, PTR_ERR(qg->usb_v), "USB voltage ADC unavailable\n");
	ret = a5_choose_profile(qg);
	if (ret)
		return ret;
	/* Learned full capacity and cycle buckets are read, never fabricated. */
	ret = regmap_read(qg->map, SDAM + 0x46, &valid);
	if (!ret && valid == 1) {
		if (!a5_read16(qg, SDAM + 0x68, &learned) && learned >= 1000 && learned <= 6000)
			qg->learned_uah = learned * 1000;
		if (!regmap_bulk_read(qg->map, SDAM + 0x58, buckets, sizeof(buckets))) {
			for (i = 0; i < 8; i++)
				sum += le16_to_cpu((__force __le16)buckets[i]);
			qg->cycles = sum / 8;
		}
	}
	ret = a5_fifo_configure(qg);
	if (ret)
		return dev_err_probe(dev, ret, "QGauge normal sampling configuration failed\n");
	ret = a5_refresh_locked(qg);
	if (ret)
		return dev_err_probe(dev, ret, "Initial physical battery sample failed\n");
	platform_set_drvdata(pdev, qg);
	cfg.drv_data = qg;
	cfg.fwnode = dev_fwnode(dev);
	qg->battery = devm_power_supply_register(dev, &a5_battery_desc, &cfg);
	if (IS_ERR(qg->battery))
		return PTR_ERR(qg->battery);
	qg->usb = devm_power_supply_register(dev, &a5_usb_desc, &cfg);
	if (IS_ERR(qg->usb))
		return PTR_ERR(qg->usb);
	ret = devm_add_action_or_reset(dev, a5_cancel_poll, qg);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		irq = platform_get_irq_byname(pdev, names[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, i ? a5_state_irq : a5_fifo_irq,
						IRQF_ONESHOT, names[i], qg);
		if (ret)
			return ret;
	}
	ret = devm_device_add_group(dev, &a5_power_group);
	if (ret)
		return ret;
	schedule_delayed_work(&qg->poll, msecs_to_jiffies(5000));
	dev_info(dev, "PBAM00 physical battery: present=%u voltage=%duV temp=%d SOC=%d\n",
		 qg->present, qg->voltage, qg->temperature, qg->seeded ? qg->capacity : -1);
	return 0;
}

static const struct of_device_id a5_qg_match[] = {
	{ .compatible = "oppo,pbam00-pmi632-qg" }, { }
};
MODULE_DEVICE_TABLE(of, a5_qg_match);
static struct platform_driver a5_qg_driver = {
	.driver = { .name = "oppo-a5-pmi632-qg", .of_match_table = a5_qg_match },
	.probe = a5_qg_probe,
};
module_platform_driver(a5_qg_driver);
MODULE_DESCRIPTION("OPPO PBAM00 physical PMI632 QGauge telemetry");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
