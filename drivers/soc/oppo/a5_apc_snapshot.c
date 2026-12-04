// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 APC rail observation. Never write a voltage or regulator register. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/sysfs.h>

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    static const unsigned int offsets[] = {4, 5, 0x40, 0x41, 0x42, 0x43, 0x45, 0x46, 0x61};
    static const char * const names[] = {"type", "subtype", "range_or_vset_lo", "vset_hi",
        "valid_lo", "valid_hi", "mode", "enable", "step"};
    struct regmap *map = dev_get_drvdata(dev);
    ssize_t n = 0;
    unsigned int i, value;
    int ret;

    n += sysfs_emit_at(buf, n, "read_only usid=1 base=2000");
    for (i = 0; i < ARRAY_SIZE(offsets); i++) {
        ret = regmap_read(map, 0x2000 + offsets[i], &value);
        if (ret)
            return ret;
        n += sysfs_emit_at(buf, n, " %s=%02x", names[i], value);
    }
    return n + sysfs_emit_at(buf, n, "\n");
}
static DEVICE_ATTR_RO(state);

static int a5_apc_snapshot_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct regmap *map;
    u32 base, usid;

    if (!of_machine_is_compatible("oppo,pbam00"))
        return -ENODEV;
    if (of_property_read_u32(dev->of_node, "reg", &base) || base != 0x2000 ||
        of_property_read_u32(dev->parent->of_node, "reg", &usid) || usid != 1)
        return -EINVAL;
    map = dev_get_regmap(dev->parent, NULL);
    if (!map)
        return -EPROBE_DEFER;
    platform_set_drvdata(pdev, map);
    return device_create_file(dev, &dev_attr_state);
}

static const struct of_device_id a5_apc_snapshot_match[] = {
    { .compatible = "oppo,pbam00-apc-pmic-snapshot" },
    {}
};
static struct platform_driver a5_apc_snapshot_driver = {
    .probe = a5_apc_snapshot_probe,
    .driver = {
        .name = "pbam00-apc-pmic-snapshot",
        .of_match_table = a5_apc_snapshot_match,
        .suppress_bind_attrs = true,
    },
};
builtin_platform_driver(a5_apc_snapshot_driver);
