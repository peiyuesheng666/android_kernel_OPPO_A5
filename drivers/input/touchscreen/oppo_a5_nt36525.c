// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO A5 PBAM00 (18031) Novatek NF NT36525 SPI touchscreen support.
 *
 * Protocol verified against the OPPO A5 4.19 Novatek NT36525 noflash driver
 * and the running PBAM00 18031 Tianma DT/firmware (FW_NF_NT36525_TIANMA.bin).
 * The incell panel owns the display bias/reset sequence; this driver registers
 * as a DRM panel follower and downloads SRAM firmware after panel prepare.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include <drm/drm_panel.h>

#define NVT_DEFAULT_FW_NAME		"tp/18031/FW_NF_NT36525_TIANMA.bin"
#define NVT_OPPO_FWUP_MAGIC		"FwUp"
#define NVT_OPPO_FWUP_HDR_LEN		0x50
#define NVT_FW_RAW_SIZE			118784
#define NVT_FW_VER_OFFSET		0x1a000
#define NVT_FW_VER_BAR_OFFSET		0x1a001
#define NVT_FW_CHECKSUM_LEN		4

#define NVT_SPI_WRITE_MASK(a)		((a) | 0x80)
#define NVT_SPI_READ_MASK(a)		((a) & 0x7f)
#define NVT_SPI_DUMMY_BYTES		1
#define NVT_SPI_CHUNK_SIZE		256

#define NVT_SWRST_N8_ADDR		0x01f01a
#define NVT_SPI_READ_FAST_ADDR		0x01f654
#define NVT_ENG_RST_ADDR		0x7fff80
#define NVT_CHIP_ID_PAGE_ADDR		0x01f600
#define NVT_CHIP_ID_OFFSET		0x4e
#define NVT_EVENT_BUF_ADDR		0x011a00
#define NVT_BOOT_RDY_ADDR		0x01f141
#define NVT_POR_CD_ADDR			0x01f61c
#define NVT_R_ILM_CHECKSUM_ADDR		0x01bf00

#define NVT_EVENT_MAP_HOST_CMD		0x50
#define NVT_EVENT_MAP_RESET_COMPLETE	0x60
#define NVT_EVENT_MAP_FWINFO		0x78

#define NVT_CMD_ENTER_SLEEP		0x11
#define NVT_RESET_STATE_INIT		0xa0
#define NVT_RESET_STATE_MAX		0xaf

#define NVT_POINT_DATA_LEN		65
#define NVT_MAX_CONTACTS		10
#define NVT_WDT_RECOVERY_MAX		10

struct nvt_bin_map {
	u32 bin_addr;
	u32 sram_addr;
	u32 size;
	u32 crc;
};

struct a5_nvt_touch {
	struct spi_device *spi;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct drm_panel_follower follower;
	struct touchscreen_properties prop;
	struct mutex state_lock;
	struct work_struct recover_work;
	const char *fw_name;
	u8 *tx_buf;
	u8 *rx_buf;
	unsigned int recovery_cnt;
	bool panel_ready;
	bool opened;
	bool irq_on;
	bool suspended;
	u8 fw_ver;
};

static u32 nvt_le32(const u8 *d)
{
	return (u32)d[0] | ((u32)d[1] << 8) | ((u32)d[2] << 16) | ((u32)d[3] << 24);
}

static u32 nvt_checksum(const u8 *data, size_t len)
{
	u32 sum = 0;
	size_t i;

	for (i = 0; i <= len; i++)
		sum += data[i];
	sum += len;
	return ~sum + 1;
}

static int nvt_spi_read(struct a5_nvt_touch *ts, u8 *buf, u16 len)
{
	struct spi_transfer t = {
		.tx_buf = ts->tx_buf,
		.rx_buf = ts->rx_buf,
		.len = len + NVT_SPI_DUMMY_BYTES,
	};
	int retry, ret = -EIO;

	if (!len || len > NVT_SPI_CHUNK_SIZE)
		return -EINVAL;

	memset(ts->tx_buf, 0, t.len);
	ts->tx_buf[0] = NVT_SPI_READ_MASK(buf[0]);

	for (retry = 0; retry < 5; retry++) {
		ret = spi_sync_transfer(ts->spi, &t, 1);
		if (!ret) {
			if (len > 1)
				memcpy(buf + 1, ts->rx_buf + 2, len - 1);
			return 0;
		}
	}
	return ret;
}

static int nvt_spi_write(struct a5_nvt_touch *ts, const u8 *buf, u16 len)
{
	struct spi_transfer t = {
		.tx_buf = ts->tx_buf,
		.len = len,
	};
	int retry, ret = -EIO;

	if (!len || len > NVT_SPI_CHUNK_SIZE + 1)
		return -EINVAL;

	memcpy(ts->tx_buf, buf, len);
	ts->tx_buf[0] = NVT_SPI_WRITE_MASK(buf[0]);

	for (retry = 0; retry < 5; retry++) {
		ret = spi_sync_transfer(ts->spi, &t, 1);
		if (!ret)
			return 0;
	}
	return ret;
}

static int nvt_set_page(struct a5_nvt_touch *ts, u32 addr)
{
	u8 buf[3] = {
		0xff,
		(addr >> 15) & 0xff,
		(addr >> 7) & 0xff,
	};

	return nvt_spi_write(ts, buf, sizeof(buf));
}

static int nvt_write_addr(struct a5_nvt_touch *ts, u32 addr, u8 data)
{
	u8 buf[2] = { addr & 0x7f, data };
	int ret;

	ret = nvt_set_page(ts, addr);
	if (ret)
		return ret;
	return nvt_spi_write(ts, buf, sizeof(buf));
}

static int nvt_bootloader_reset(struct a5_nvt_touch *ts)
{
	int ret;

	ret = nvt_write_addr(ts, NVT_SWRST_N8_ADDR, 0x69);
	if (ret)
		return ret;
	msleep(5);
	return nvt_write_addr(ts, NVT_SPI_READ_FAST_ADDR, 0x01);
}

static int nvt_eng_reset(struct a5_nvt_touch *ts)
{
	int ret;

	ret = nvt_write_addr(ts, NVT_ENG_RST_ADDR, 0x5a);
	if (ret)
		return ret;
	msleep(1);
	return 0;
}

static int nvt_check_chip_id(struct a5_nvt_touch *ts)
{
	u8 buf[7];
	int retry, ret;

	for (retry = 0; retry < 5; retry++) {
		ret = nvt_bootloader_reset(ts);
		if (ret)
			continue;
		ret = nvt_set_page(ts, NVT_CHIP_ID_PAGE_ADDR);
		if (ret)
			continue;
		memset(buf, 0, sizeof(buf));
		buf[0] = NVT_CHIP_ID_OFFSET;
		ret = nvt_spi_read(ts, buf, sizeof(buf));
		if (ret)
			continue;
		if (buf[4] == 0x25 && buf[5] == 0x65 && buf[6] == 0x03) {
			dev_info(&ts->spi->dev,
				 "NT36525 trim id: %02x:%02x:%02x (raw %*ph)\n",
				 buf[4], buf[5], buf[6], 6, &buf[1]);
			return 0;
		}
		dev_warn(&ts->spi->dev,
			 "unexpected chip id bytes: %*ph\n", 6, &buf[1]);
		msleep(5);
	}
	return -ENODEV;
}

static int nvt_extract_fw_payload(const struct firmware *fw,
				  const u8 **data_out, size_t *size_out)
{
	const u8 *data = fw->data;
	size_t size = fw->size;
	u32 inner_size;

	if (size >= NVT_OPPO_FWUP_HDR_LEN + NVT_FW_RAW_SIZE &&
	    !memcmp(data, NVT_OPPO_FWUP_MAGIC, 4)) {
		inner_size = nvt_le32(data + 0x0c);
		if (inner_size != NVT_FW_RAW_SIZE ||
		    NVT_OPPO_FWUP_HDR_LEN + inner_size > size)
			return -EINVAL;
		data += NVT_OPPO_FWUP_HDR_LEN;
		size = inner_size;
	}

	if (size != NVT_FW_RAW_SIZE)
		return -EINVAL;
	if ((u32)data[NVT_FW_VER_OFFSET] + data[NVT_FW_VER_BAR_OFFSET] != 0xff)
		return -EINVAL;
	if (nvt_checksum(data, size - NVT_FW_CHECKSUM_LEN - 1) !=
	    nvt_le32(data + size - NVT_FW_CHECKSUM_LEN))
		return -EINVAL;

	*data_out = data;
	*size_out = size;
	return 0;
}

static int nvt_parse_bin_map(const u8 *fwdata, size_t fwsize,
			     struct nvt_bin_map **map_out, u32 *count_out)
{
	u32 end = nvt_le32(fwdata);
	u32 pos = 0x30;
	u32 info_sec_num = 0, ovly_sec_num = 0, total, i;
	struct nvt_bin_map *map;

	if (end < 0x30 || end > fwsize)
		return -EINVAL;
	while (pos + 0x10 <= end) {
		info_sec_num++;
		pos += 0x10;
	}
	if (fwdata[0x28] & 0x10)
		ovly_sec_num = fwdata[0x28] & 0x0f;

	total = 2 + info_sec_num + ovly_sec_num;
	if (!total || total > 32)
		return -EINVAL;

	map = kcalloc(total, sizeof(*map), GFP_KERNEL);
	if (!map)
		return -ENOMEM;

	for (i = 0; i < total; i++) {
		if (i < 2) {
			map[i].bin_addr = nvt_le32(fwdata + i * 12);
			map[i].sram_addr = nvt_le32(fwdata + 4 + i * 12);
			map[i].size = nvt_le32(fwdata + 8 + i * 12);
		} else if (i < 2 + info_sec_num) {
			pos = 0x30 + 0x10 * (i - 2);
			map[i].sram_addr = nvt_le32(fwdata + pos);
			map[i].size = nvt_le32(fwdata + pos + 4);
			map[i].bin_addr = nvt_le32(fwdata + pos + 8);
		} else {
			pos = map[1].bin_addr + 0x10 * (i - 2 - info_sec_num);
			if (pos + 0x0c > fwsize) {
				kfree(map);
				return -EINVAL;
			}
			map[i].sram_addr = nvt_le32(fwdata + pos);
			map[i].size = nvt_le32(fwdata + pos + 4);
			map[i].bin_addr = nvt_le32(fwdata + pos + 8);
		}

		if (map[i].size &&
		    (map[i].bin_addr >= fwsize ||
		     map[i].size >= fwsize - map[i].bin_addr)) {
			kfree(map);
			return -EINVAL;
		}
		if (map[i].size)
			map[i].crc = nvt_checksum(fwdata + map[i].bin_addr,
						  map[i].size);
	}

	*map_out = map;
	*count_out = total;
	return 0;
}

static int nvt_write_partitions(struct a5_nvt_touch *ts, const u8 *fwdata,
				size_t fwsize, const struct nvt_bin_map *map,
				u32 count)
{
	u8 chunk[NVT_SPI_CHUNK_SIZE + 1];
	u32 i;

	for (i = 0; i < count; i++) {
		u32 sram = map[i].sram_addr;
		u32 bin = map[i].bin_addr;
		u32 rem;
		int ret;

		if (!map[i].size)
			continue;
		if (bin >= fwsize || map[i].size >= fwsize - bin)
			return -EINVAL;
		rem = map[i].size + 1;

		while (rem) {
			u16 len = min_t(u32, rem, NVT_SPI_CHUNK_SIZE);

			ret = nvt_set_page(ts, sram);
			if (ret)
				return ret;
			chunk[0] = sram & 0x7f;
			memcpy(chunk + 1, fwdata + bin, len);
			ret = nvt_spi_write(ts, chunk, len + 1);
			if (ret)
				return ret;
			sram += len;
			bin += len;
			rem -= len;
		}
	}
	return 0;
}

static int nvt_wait_reset_state(struct a5_nvt_touch *ts, u8 state, int retries)
{
	u8 buf[6];
	int i, ret;

	for (i = 0; i < retries; i++) {
		msleep(10);
		memset(buf, 0, sizeof(buf));
		buf[0] = NVT_EVENT_MAP_RESET_COMPLETE;
		ret = nvt_spi_read(ts, buf, sizeof(buf));
		if (ret)
			return ret;
		if (buf[1] >= state && buf[1] <= NVT_RESET_STATE_MAX)
			return 0;
	}
	return -ETIMEDOUT;
}

static int nvt_verify_fw_checksum(struct a5_nvt_touch *ts,
				  const struct nvt_bin_map *map, u32 count)
{
	u8 buf[1 + 32 * 4];
	u32 len = count * 4;
	u32 i;
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;

	ret = nvt_set_page(ts, NVT_R_ILM_CHECKSUM_ADDR);
	if (ret)
		return ret;

	memset(buf, 0, len + 1);
	buf[0] = NVT_R_ILM_CHECKSUM_ADDR & 0x7f;
	ret = nvt_spi_read(ts, buf, len + 1);
	if (ret)
		return ret;

	for (i = 0; i < count; i++) {
		u32 fw_crc = nvt_le32(buf + 1 + i * 4);

		if (!map[i].size)
			continue;
		if (map[i].crc != fw_crc) {
			dev_err(&ts->spi->dev,
				"FW part %u checksum mismatch: bin=%#x fw=%#x\n",
				i, map[i].crc, fw_crc);
			return -EIO;
		}
	}

	return nvt_set_page(ts, NVT_EVENT_BUF_ADDR);
}

static int nvt_download_firmware(struct a5_nvt_touch *ts)
{
	const struct firmware *fw = NULL;
	struct nvt_bin_map *map = NULL;
	const u8 *fwdata;
	size_t fwsize;
	u32 count = 0;
	u8 info[3] = { NVT_EVENT_MAP_FWINFO, 0, 0 };
	int attempt, ret;

	ret = request_firmware(&fw, ts->fw_name, &ts->spi->dev);
	if (ret) {
		dev_err(&ts->spi->dev, "request_firmware(%s) failed: %d\n",
			ts->fw_name, ret);
		return ret;
	}

	ret = nvt_extract_fw_payload(fw, &fwdata, &fwsize);
	if (ret) {
		dev_err(&ts->spi->dev, "invalid NT36525 firmware %s (%zu B): %d\n",
			ts->fw_name, fw->size, ret);
		goto out_release;
	}

	ret = nvt_parse_bin_map(fwdata, fwsize, &map, &count);
	if (ret)
		goto out_release;

	for (attempt = 0; attempt < 3; attempt++) {
		/* Logical 1 asserts active-low GPIO99 reset (physical LOW). */
		if (ts->reset_gpio)
			gpiod_set_value_cansleep(ts->reset_gpio, 1);
		msleep(1);
		ret = nvt_eng_reset(ts);
		if (ts->reset_gpio)
			gpiod_set_value_cansleep(ts->reset_gpio, 0);
		if (ret)
			continue;
		msleep(10);

		ret = nvt_bootloader_reset(ts);
		if (ret)
			continue;
		ret = nvt_write_addr(ts, NVT_EVENT_BUF_ADDR | NVT_EVENT_MAP_RESET_COMPLETE, 0x00);
		if (ret)
			continue;
		ret = nvt_write_partitions(ts, fwdata, fwsize, map, count);
		if (ret)
			continue;
		ret = nvt_write_addr(ts, NVT_BOOT_RDY_ADDR, 1);
		if (ret)
			continue;
		msleep(5);
		ret = nvt_write_addr(ts, NVT_BOOT_RDY_ADDR, 0);
		if (ret)
			continue;
		ret = nvt_write_addr(ts, NVT_POR_CD_ADDR, 0xa0);
		if (ret)
			continue;
		ret = nvt_set_page(ts, NVT_EVENT_BUF_ADDR);
		if (ret)
			continue;
		ret = nvt_wait_reset_state(ts, NVT_RESET_STATE_INIT, 10);
		if (ret)
			continue;
		ret = nvt_verify_fw_checksum(ts, map, count);
		if (!ret)
			break;
	}

	if (!ret) {
		if (!nvt_spi_read(ts, info, sizeof(info)))
			ts->fw_ver = info[1];
		dev_info(&ts->spi->dev,
			 "NT36525 FW %s ready (ver=%#x, parts=%u)\n",
			 ts->fw_name, ts->fw_ver, count);
	}

	kfree(map);
out_release:
	release_firmware(fw);
	return ret;
}

static void nvt_release_all(struct a5_nvt_touch *ts)
{
	int i;

	for (i = 0; i < NVT_MAX_CONTACTS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static bool nvt_pattern_all(const u8 *data, u8 a, u8 b)
{
	int i;

	for (i = 1; i < 7; i++) {
		if (data[i] != a && data[i] != b)
			return false;
	}
	return true;
}

static void nvt_recover_work(struct work_struct *work)
{
	struct a5_nvt_touch *ts = container_of(work, struct a5_nvt_touch, recover_work);

	mutex_lock(&ts->state_lock);
	if (ts->panel_ready && !ts->suspended) {
		if (ts->irq_on) {
			disable_irq(ts->spi->irq);
			ts->irq_on = false;
		}
		nvt_release_all(ts);
		if (!nvt_download_firmware(ts)) {
			enable_irq(ts->spi->irq);
			ts->irq_on = true;
		}
	}
	mutex_unlock(&ts->state_lock);
}

static irqreturn_t nvt_irq(int irq, void *data)
{
	struct a5_nvt_touch *ts = data;
	u8 point_data[NVT_POINT_DATA_LEN + 2];
	unsigned int active = 0;
	int i, ret;

	memset(point_data, 0, sizeof(point_data));
	ret = nvt_spi_read(ts, point_data, sizeof(point_data));
	if (ret) {
		dev_err_ratelimited(&ts->spi->dev, "SPI point read failed: %d\n", ret);
		return IRQ_HANDLED;
	}

	if (nvt_pattern_all(point_data, 0xfd, 0xfe)) {
		if (++ts->recovery_cnt > NVT_WDT_RECOVERY_MAX) {
			ts->recovery_cnt = 0;
			schedule_work(&ts->recover_work);
		}
		return IRQ_HANDLED;
	}
	ts->recovery_cnt = 0;

	if (nvt_pattern_all(point_data, 0x77, 0x77))
		return IRQ_HANDLED;

	for (i = 0; i < NVT_MAX_CONTACTS; i++) {
		unsigned int pos = 1 + 6 * i;
		unsigned int id = (point_data[pos] >> 3);
		unsigned int status = point_data[pos] & 0x07;
		unsigned int x, y, w, p;

		if (!id || id > NVT_MAX_CONTACTS)
			continue;
		if (status != 0x01 && status != 0x02)
			continue;

		x = ((unsigned int)point_data[pos + 1] << 4) |
		    (point_data[pos + 3] >> 4);
		y = ((unsigned int)point_data[pos + 2] << 4) |
		    (point_data[pos + 3] & 0x0f);
		if (x > ts->prop.max_x || y > ts->prop.max_y)
			continue;

		w = point_data[pos + 4] ? point_data[pos + 4] : 1;
		if (i < 2)
			p = min_t(unsigned int,
				  point_data[pos + 5] + ((unsigned int)point_data[i + 63] << 8),
				  1000);
		else
			p = point_data[pos + 5];
		if (!p)
			p = 1;

		id--;
		active |= BIT(id);
		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, w);
		input_report_abs(ts->input, ABS_MT_PRESSURE, p);
	}

	for (i = 0; i < NVT_MAX_CONTACTS; i++) {
		if (!(active & BIT(i))) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;
}

static int nvt_enter_sleep(struct a5_nvt_touch *ts)
{
	u8 buf[2] = { NVT_EVENT_MAP_HOST_CMD, NVT_CMD_ENTER_SLEEP };
	int ret;

	ret = nvt_set_page(ts, NVT_EVENT_BUF_ADDR);
	if (ret)
		return ret;
	return nvt_spi_write(ts, buf, sizeof(buf));
}

static int nvt_panel_prepared(struct drm_panel_follower *follower)
{
	struct a5_nvt_touch *ts = container_of(follower, struct a5_nvt_touch, follower);
	int ret;

	mutex_lock(&ts->state_lock);
	ret = nvt_check_chip_id(ts);
	if (ret)
		goto out;
	ret = nvt_download_firmware(ts);
	if (ret)
		goto out;
	ts->panel_ready = true;
	if (ts->opened && !ts->suspended && !ts->irq_on) {
		enable_irq(ts->spi->irq);
		ts->irq_on = true;
	}
out:
	mutex_unlock(&ts->state_lock);
	if (ret)
		dev_err(&ts->spi->dev, "NT36525 init after panel reset failed: %d\n", ret);
	return ret;
}

static int nvt_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct a5_nvt_touch *ts = container_of(follower, struct a5_nvt_touch, follower);

	cancel_work_sync(&ts->recover_work);
	mutex_lock(&ts->state_lock);
	if (ts->irq_on) {
		disable_irq(ts->spi->irq);
		ts->irq_on = false;
	}
	if (ts->panel_ready && !ts->suspended)
		nvt_enter_sleep(ts);
	ts->panel_ready = false;
	nvt_release_all(ts);
	mutex_unlock(&ts->state_lock);
	return 0;
}

static const struct drm_panel_follower_funcs nvt_panel_funcs = {
	.panel_prepared = nvt_panel_prepared,
	.panel_unpreparing = nvt_panel_unpreparing,
};

static int nvt_open(struct input_dev *input)
{
	struct a5_nvt_touch *ts = input_get_drvdata(input);

	mutex_lock(&ts->state_lock);
	ts->opened = true;
	if (ts->panel_ready && !ts->suspended && !ts->irq_on) {
		enable_irq(ts->spi->irq);
		ts->irq_on = true;
	}
	mutex_unlock(&ts->state_lock);
	return 0;
}

static void nvt_close(struct input_dev *input)
{
	struct a5_nvt_touch *ts = input_get_drvdata(input);

	mutex_lock(&ts->state_lock);
	ts->opened = false;
	if (ts->irq_on) {
		disable_irq(ts->spi->irq);
		ts->irq_on = false;
	}
	mutex_unlock(&ts->state_lock);
}

static int nvt_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct a5_nvt_touch *ts;
	int ret;

	if (!of_machine_is_compatible("oppo,pbam00"))
		return -ENODEV;
	if (spi->controller->flags & SPI_CONTROLLER_HALF_DUPLEX)
		return -EOPNOTSUPP;
	if (spi->irq <= 0)
		return -EINVAL;

	spi->bits_per_word = 8;
	spi->mode = SPI_MODE_0;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "SPI setup failed\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->tx_buf = devm_kzalloc(dev, NVT_SPI_CHUNK_SIZE + NVT_SPI_DUMMY_BYTES + 2,
				  GFP_KERNEL);
	ts->rx_buf = devm_kzalloc(dev, NVT_SPI_CHUNK_SIZE + NVT_SPI_DUMMY_BYTES + 2,
				  GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf)
		return -ENOMEM;

	ts->spi = spi;
	spi_set_drvdata(spi, ts);
	mutex_init(&ts->state_lock);
	INIT_WORK(&ts->recover_work, nvt_recover_work);

	if (of_property_read_string(dev->of_node, "firmware-name", &ts->fw_name))
		ts->fw_name = NVT_DEFAULT_FW_NAME;

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "failed to get reset GPIO\n");

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;
	ts->input->name = "PBAM00 NT36525 touchscreen";
	ts->input->id.bustype = BUS_SPI;
	ts->input->open = nvt_open;
	ts->input->close = nvt_close;
	input_set_drvdata(ts->input, ts);
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, 719, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, 1519, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 1000, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);
	ret = input_mt_init_slots(ts->input, NVT_MAX_CONTACTS, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, spi->irq, NULL, nvt_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					dev_name(dev), ts);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request touch IRQ\n");

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ts->follower.funcs = &nvt_panel_funcs;
	ret = devm_drm_panel_add_follower(dev, &ts->follower);
	if (ret)
		return dev_err_probe(dev, ret, "cannot follow incell panel power\n");

	return 0;
}

static void nvt_remove(struct spi_device *spi)
{
	struct a5_nvt_touch *ts = spi_get_drvdata(spi);

	cancel_work_sync(&ts->recover_work);
}

static int nvt_suspend(struct device *dev)
{
	struct a5_nvt_touch *ts = dev_get_drvdata(dev);

	mutex_lock(&ts->state_lock);
	if (ts->irq_on) {
		disable_irq(ts->spi->irq);
		ts->irq_on = false;
	}
	if (ts->panel_ready)
		nvt_enter_sleep(ts);
	ts->suspended = true;
	nvt_release_all(ts);
	mutex_unlock(&ts->state_lock);
	return 0;
}

static int nvt_resume(struct device *dev)
{
	struct a5_nvt_touch *ts = dev_get_drvdata(dev);

	mutex_lock(&ts->state_lock);
	ts->suspended = false;
	mutex_unlock(&ts->state_lock);
	/* Panel prepare follower re-downloads SRAM firmware and re-enables IRQ. */
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nvt_pm, nvt_suspend, nvt_resume);

static const struct spi_device_id nvt_spi_ids[] = {
	{ "pbam00-nt36525", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, nvt_spi_ids);

static const struct of_device_id nvt_of_match[] = {
	{ .compatible = "oppo,pbam00-nt36525" },
	{ }
};
MODULE_DEVICE_TABLE(of, nvt_of_match);

static struct spi_driver nvt_driver = {
	.driver = {
		.name = "oppo-a5-nt36525",
		.of_match_table = nvt_of_match,
		.pm = pm_sleep_ptr(&nvt_pm),
	},
	.id_table = nvt_spi_ids,
	.probe = nvt_probe,
	.remove = nvt_remove,
};
module_spi_driver(nvt_driver);

MODULE_DESCRIPTION("OPPO A5 PBAM00 Novatek NF NT36525 SPI touchscreen");
MODULE_LICENSE("GPL");
