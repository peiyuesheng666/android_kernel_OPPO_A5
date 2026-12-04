// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 PM8953 secondary USID: its regulator bank has no revision block.
 * The generic PMIC fallback assumes one USID for unlisted PM8953 and tries
 * to read revision registers from USID1. Provide only the A5 APC bank.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/spmi.h>

static const struct regmap_config a5_apc_pmic_regmap = {
    .reg_bits = 16,
    .val_bits = 8,
    .max_register = 0xffff,
    .fast_io = true,
};

static int a5_apc_pmic_probe(struct spmi_device *sdev)
{
    struct regmap *map;

    if (!of_machine_is_compatible("oppo,pbam00") || sdev->usid != 1 ||
        !of_device_is_compatible(sdev->dev.of_node, "qcom,pm8953"))
        return -ENODEV;
    map = devm_regmap_init_spmi_ext(sdev, &a5_apc_pmic_regmap);
    if (IS_ERR(map))
        return PTR_ERR(map);
    /* Populate only explicitly declared A5 children; no register writes. */
    return devm_of_platform_populate(&sdev->dev);
}

static const struct of_device_id a5_apc_pmic_match[] = {
    { .compatible = "oppo,pbam00-pm8953-apc" },
    {}
};
static struct spmi_driver a5_apc_pmic_driver = {
    .probe = a5_apc_pmic_probe,
    .driver = {
        .name = "pbam00-pm8953-apc",
        .of_match_table = a5_apc_pmic_match,
        .suppress_bind_attrs = true,
    },
};
module_spmi_driver(a5_apc_pmic_driver);
MODULE_LICENSE("GPL");
