// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00: leave the second A53 cluster on a voted, bounded auxiliary clock.
 * The A5 downstream clock-cpu-8953.c documents the mux and update handshake.
 * Firmware leaves c0 on GPLL0/1 but c1 on XO. Use GPLL0/2 (400 MHz), without
 * programming the shared CPU PLL, rail voltage, CCI, or the running c0 mux.
 * Optional CCF/cpufreq exposes only existing auxiliary /1 and /2 states.
 * Full CPU PLL/CPR and thermal support remains a separate integration step.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>

#define A5_MUX_MASK 0x71f
#define A5_C0_AUX 0x401
#define A5_C1_AUX 0x403
#define A5_UPDATE BIT(0)

/* CPU clock provider for the two PBAM00 cluster muxes already owned here.
 * GPLL0 remains fixed and voted by the boot handoff. CPR/CPU PLL support is
 * not implemented: only the existing auxiliary /1 and /2 states are exposed.
 * Both clusters share the A5 APC supply; /1 is the observed c0 boot state.
 */
struct a5_aux_clock {
	struct clk_hw hw;
	struct device *dev;
	void __iomem *c0;
	struct regmap *c1;
	bool cluster1;
	bool failed;
};

static int a5_aux_read(struct a5_aux_clock *clock, unsigned int offset, u32 *value)
{
	if (clock->cluster1)
		return regmap_read(clock->c1, 0x50 + offset, value);
	*value = readl(clock->c0 + offset);
	return 0;
}

static unsigned long a5_aux_recalc_rate(struct clk_hw *hw, unsigned long parent)
{
	struct a5_aux_clock *clock = container_of(hw, struct a5_aux_clock, hw);
	u32 cfg;

	if (a5_aux_read(clock, 4, &cfg) ||
	    (cfg != A5_C0_AUX && cfg != A5_C1_AUX))
		return 0;
	return DIV_ROUND_CLOSEST(parent, cfg == A5_C0_AUX ? 1 : 2);
}

static int a5_aux_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	struct clk_hw *parent = clk_hw_get_parent(hw);
	unsigned long high = clk_hw_get_rate(parent);
	unsigned long low = DIV_ROUND_CLOSEST(high, 2);
	unsigned long target = req->rate < high * 3 / 4 ? low : high;

	if (target < req->min_rate)
		target = high;
	if (target > req->max_rate)
		target = low;
	if (target < req->min_rate || target > req->max_rate)
		return -EINVAL;
	req->best_parent_hw = parent;
	req->best_parent_rate = high;
	req->rate = target;
	return 0;
}

static int a5_aux_set_rate(struct clk_hw *hw, unsigned long rate,
			 unsigned long parent)
{
	struct a5_aux_clock *clock = container_of(hw, struct a5_aux_clock, hw);
	u32 cfg, cmd, target, value;
	int ret;

	if (clock->failed)
		return -EIO;
	if (parent < 799000000 || parent > 801000000)
		return -EINVAL;
	if (rate == parent)
		target = A5_C0_AUX;
	else if (rate == DIV_ROUND_CLOSEST(parent, 2))
		target = A5_C1_AUX;
	else
		return -EINVAL;
	ret = a5_aux_read(clock, 0, &cmd);
	if (ret)
		return ret;
	ret = a5_aux_read(clock, 4, &cfg);
	if (ret)
		return ret;
	if ((cmd & A5_UPDATE) || (cfg != A5_C0_AUX && cfg != A5_C1_AUX))
		return -EBUSY;
	if (cfg == target)
		return 0;

	/* CCF serializes rate changes. The c1 page belongs to the mailbox;
	 * keep using its syscon, touching only the cluster clock registers.
	 */
	if (clock->cluster1) {
		ret = regmap_write(clock->c1, 0x54, target);
		if (!ret)
			ret = regmap_update_bits(clock->c1, 0x50, A5_UPDATE, A5_UPDATE);
		if (!ret)
			ret = regmap_read_poll_timeout(clock->c1, 0x50, value,
						      !(value & A5_UPDATE), 1, 1000);
	} else {
		writel(target, clock->c0 + 4);
		writel(cmd | A5_UPDATE, clock->c0);
		ret = readl_poll_timeout(clock->c0, value,
					!(value & A5_UPDATE), 1, 1000);
	}
	if (!ret)
		ret = a5_aux_read(clock, 4, &value);
	if (ret || value != target) {
		/* Do not race a stalled update with a rollback or release GPLL0. */
		clock->failed = true;
		dev_err(clock->dev, "cluster%u clock update failed: %d\n",
			clock->cluster1, ret);
		return ret ?: -EIO;
	}
	return 0;
}

static const struct clk_ops a5_aux_ops = {
	.recalc_rate = a5_aux_recalc_rate,
	.determine_rate = a5_aux_determine_rate,
	.set_rate = a5_aux_set_rate,
};

static int a5_aux_register(struct device *dev, void __iomem *c0, struct regmap *c1)
{
	const struct clk_parent_data parent = { .fw_name = "aux" };
	struct clk_hw_onecell_data *provider;
	unsigned int i;
	int ret;

	if (!of_property_present(dev->of_node, "oppo,aux-cpufreq"))
		return 0;
	provider = devm_kzalloc(dev, struct_size(provider, hws, 2), GFP_KERNEL);
	if (!provider)
		return -ENOMEM;
	provider->num = 2;
	for (i = 0; i < 2; i++) {
		struct a5_aux_clock *clock;
		struct clk_init_data init = {
			.name = i ? "pbam00-c1-aux" : "pbam00-c0-aux",
			.ops = &a5_aux_ops,
			.parent_data = &parent,
			.num_parents = 1,
			.flags = CLK_GET_RATE_NOCACHE,
		};

		clock = devm_kzalloc(dev, sizeof(*clock), GFP_KERNEL);
		if (!clock)
			return -ENOMEM;
		clock->dev = dev;
		clock->c0 = c0;
		clock->c1 = c1;
		clock->cluster1 = i;
		clock->hw.init = &init;
		ret = devm_clk_hw_register(dev, &clock->hw);
		if (ret)
			return ret;
		provider->hws[i] = &clock->hw;
	}
	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, provider);
}

static int a5_cpu_boot_clock_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct resource *res;
    void __iomem *c0;
    struct regmap *c1;
    struct device_node *apcs;
    struct resource apcs_resource;
    struct clk *aux;
    unsigned long aux_rate;
    u32 c0_cfg, c1_cfg, c1_cmd, value, branch;
    int ret;

    if (!of_machine_is_compatible("oppo,pbam00"))
        return -ENODEV;
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res || res->start != 0xb011050 || resource_size(res) != 0xc)
        return -EINVAL;
    /* The upstream APCS mailbox owns this page. Share its syscon regmap;
     * requesting or independently writing that MMIO resource is incorrect.
     */
    apcs = of_parse_phandle(dev->of_node, "oppo,c1-syscon", 0);
    if (!apcs)
        return -EINVAL;
    ret = of_address_to_resource(apcs, 0, &apcs_resource);
    if (!ret && (apcs_resource.start != 0xb011000 ||
            resource_size(&apcs_resource) != 0x1000))
        ret = -EINVAL;
    of_node_put(apcs);
    if (ret)
        return ret;
    c1 = syscon_regmap_lookup_by_phandle(dev->of_node, "oppo,c1-syscon");
    if (IS_ERR(c1))
        return dev_err_probe(dev, PTR_ERR(c1), "APCS syscon unavailable\n");
    res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
    if (!res || res->start != 0xb111050 || resource_size(res) != 0xc)
        return -EINVAL;
    c0 = devm_ioremap_resource(dev, res);
    if (IS_ERR(c0))
        return PTR_ERR(c0);
    aux = devm_clk_get(dev, "aux");
    if (IS_ERR(aux))
        return dev_err_probe(dev, PTR_ERR(aux), "GPLL0 clock unavailable\n");
    /* Fractional PLL recalc returns an integer rounded from the HW ratio. */
    aux_rate = clk_get_rate(aux);
    dev_info(dev, "PBAM00_CPU_BOOT_CLOCK: reported auxiliary rate=%lu\n", aux_rate);
    if (aux_rate < 799000000 || aux_rate > 801000000)
        return dev_err_probe(dev, -EINVAL, "unrecognized GPLL0 rate=%lu\n", aux_rate);
    c0_cfg = readl(c0 + 4);
    ret = regmap_read(c1, 0x54, &c1_cfg);
    if (ret)
        return ret;
    ret = regmap_read(c1, 0x50, &c1_cmd);
    if (ret)
        return ret;
    if ((readl(c0) & A5_UPDATE) || (c1_cmd & A5_UPDATE) ||
            c0_cfg != A5_C0_AUX || (c1_cfg != 0 && c1_cfg != A5_C1_AUX))
        return dev_err_probe(dev, -EINVAL,
                "unrecognized handoff c0=%08x c1=%08x cmd=%08x\n",
                c0_cfg, c1_cfg, c1_cmd);
    ret = clk_prepare_enable(aux);
    if (ret)
        return dev_err_probe(dev, ret, "cannot vote GPLL0\n");
    if (c1_cfg != A5_C1_AUX) {
        ret = regmap_write(c1, 0x54, A5_C1_AUX);
        if (!ret)
            ret = regmap_update_bits(c1, 0x50, A5_UPDATE, A5_UPDATE);
        if (!ret)
            ret = regmap_read_poll_timeout(c1, 0x50, value, !(value & A5_UPDATE), 1, 1000);
        if (!ret)
            ret = regmap_read(c1, 0x54, &value);
        if (ret || value != A5_C1_AUX) {
            /* Keep the source voted even if the hardware update stalls. */
            dev_err(dev, "PBAM00_CPU_BOOT_CLOCK: update failed ret=%d; source retained\n", ret);
            return ret ?: -EIO;
        }
    }
    ret = regmap_update_bits(c1, 0x58, BIT(0), BIT(0));
    if (!ret)
        ret = regmap_read(c1, 0x58, &branch);
    if (ret)
        return ret;
    dev_info(dev, "PBAM00_CPU_BOOT_CLOCK: c0=%08x c1=%08x branch=%08x aux=%lu rate=400000000; source vote retained\n",
            readl(c0 + 4), A5_C1_AUX, branch, clk_get_rate(aux));
	return a5_aux_register(dev, c0, c1);
}

static const struct of_device_id a5_cpu_boot_clock_of_match[] = {
    { .compatible = "oppo,pbam00-cpu-boot-clock" },
    { }
};
static struct platform_driver a5_cpu_boot_clock_driver = {
    .probe = a5_cpu_boot_clock_probe,
    .driver = {
        .name = "pbam00-cpu-boot-clock",
        .of_match_table = a5_cpu_boot_clock_of_match,
        .suppress_bind_attrs = true,
    },
};
builtin_platform_driver(a5_cpu_boot_clock_driver);
