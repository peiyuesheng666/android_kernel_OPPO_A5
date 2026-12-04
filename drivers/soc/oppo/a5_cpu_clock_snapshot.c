// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 clock diagnostics: read existing PLL/mux state, never program it. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/sysfs.h>

static void __iomem *a5_cpu_pll;
static void __iomem *a5_cpu_mux[3];
static const char * const a5_mux_names[] = { "c0", "c1", "cci" };

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    ssize_t n = 0;
    int i;

    n += sysfs_emit_at(buf, n, "read_only pll_mode=%08x pll_l=%08x pll_alpha=%08x pll_user=%08x\n",
            readl(a5_cpu_pll), readl(a5_cpu_pll + 8),
            readl(a5_cpu_pll + 0x10), readl(a5_cpu_pll + 0x18));
    for (i = 0; i < 3; ++i)
        n += sysfs_emit_at(buf, n, "%s_cmd=%08x %s_cfg=%08x\n",
                a5_mux_names[i], readl(a5_cpu_mux[i]),
                a5_mux_names[i], readl(a5_cpu_mux[i] + 4));
    return n;
}
static struct kobj_attribute state_attr = __ATTR_RO(state);

static int __init a5_cpu_clock_snapshot_init(void)
{
    static const resource_size_t bases[] = {0xb116000, 0xb111050, 0xb011050, 0xb1d1050};
    struct device_node *node;
    struct resource resource;
    struct kobject *directory;
    char *snapshot;
    void __iomem *mapped[4] = {};
    int i, ret = -EINVAL;

    if (!of_machine_is_compatible("oppo,pbam00"))
        return 0;
    node = of_find_compatible_node(NULL, NULL, "oppo,pbam00-cpu-clock-snapshot");
    if (!node || !of_device_is_available(node)) {
        of_node_put(node);
        return 0;
    }
    for (i = 0; i < 4; ++i) {
        if (of_address_to_resource(node, i, &resource) || resource.start != bases[i] ||
                resource_size(&resource) != (i ? 8 : 0x1c))
            goto out;
        mapped[i] = ioremap(resource.start, resource_size(&resource));
        if (!mapped[i]) { ret = -ENOMEM; goto out; }
    }
    a5_cpu_pll = mapped[0];
    for (i = 0; i < 3; ++i)
        a5_cpu_mux[i] = mapped[i + 1];
    directory = kobject_create_and_add("a5_cpu_clock_snapshot", kernel_kobj);
    if (!directory) { ret = -ENOMEM; goto out; }
    ret = sysfs_create_file(directory, &state_attr.attr);
    if (ret) { kobject_put(directory); goto out; }
    snapshot = (char *)__get_free_page(GFP_KERNEL);
    if (snapshot) {
        state_show(NULL, NULL, snapshot);
        pr_info("PBAM00_CPU_CLOCK: %s", snapshot);
        free_page((unsigned long)snapshot);
    }
    of_node_put(node);
    return 0;
out:
    for (i = 0; i < 4; ++i)
        if (mapped[i]) iounmap(mapped[i]);
    of_node_put(node);
    return ret;
}
subsys_initcall(a5_cpu_clock_snapshot_init);
