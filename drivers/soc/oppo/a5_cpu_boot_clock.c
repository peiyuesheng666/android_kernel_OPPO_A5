// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00: leave the second A53 cluster on a voted, bounded auxiliary clock.
 * The A5 downstream clock-cpu-8953.c documents the mux and update handshake.
 * Firmware leaves c0 on GPLL0/1 but c1 on XO. Use GPLL0/2 (400 MHz), without
 * programming the shared CPU PLL, rail voltage, CCI, or the running c0 mux.
 * Full OPP/thermal/cpufreq support remains a separate integration step.
 */
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>

#define A5_MUX_MASK 0x71f
#define A5_C0_AUX 0x401
#define A5_C1_AUX 0x403
#define A5_UPDATE BIT(0)

static int a5_cpu_boot_clock_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct resource *res;
    void __iomem *c0, *c1;
    struct clk *aux;
    u32 c0_cfg, c1_cfg, c1_cmd, value, branch;
    int ret;

    if (!of_machine_is_compatible("oppo,pbam00"))
        return -ENODEV;
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res || res->start != 0xb011050 || resource_size(res) != 0xc)
        return -EINVAL;
    c1 = devm_ioremap_resource(dev, res);
    if (IS_ERR(c1))
        return PTR_ERR(c1);
    res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
    if (!res || res->start != 0xb111050 || resource_size(res) != 0xc)
        return -EINVAL;
    c0 = devm_ioremap_resource(dev, res);
    if (IS_ERR(c0))
        return PTR_ERR(c0);
    aux = devm_clk_get(dev, "aux");
    if (IS_ERR(aux))
        return dev_err_probe(dev, PTR_ERR(aux), "GPLL0 clock unavailable\n");
    if (clk_get_rate(aux) != 800000000)
        return dev_err_probe(dev, -EINVAL, "unrecognized GPLL0 rate\n");
    c0_cfg = readl(c0 + 4);
    c1_cfg = readl(c1 + 4);
    c1_cmd = readl(c1);
    if ((readl(c0) & A5_UPDATE) || (c1_cmd & A5_UPDATE) ||
            c0_cfg != A5_C0_AUX || (c1_cfg != 0 && c1_cfg != A5_C1_AUX))
        return dev_err_probe(dev, -EINVAL,
                "unrecognized handoff c0=%08x c1=%08x cmd=%08x\n",
                c0_cfg, c1_cfg, c1_cmd);
    ret = clk_prepare_enable(aux);
    if (ret)
        return dev_err_probe(dev, ret, "cannot vote GPLL0\n");
    if (c1_cfg != A5_C1_AUX) {
        writel(A5_C1_AUX, c1 + 4);
        writel(c1_cmd | A5_UPDATE, c1);
        ret = readl_poll_timeout_atomic(c1, value, !(value & A5_UPDATE), 1, 1000);
        if (ret || readl(c1 + 4) != A5_C1_AUX) {
            /* Keep the source voted even if the hardware update stalls. */
            dev_err(dev, "PBAM00_CPU_BOOT_CLOCK: update failed cmd=%08x cfg=%08x; source retained\n",
                    readl(c1), readl(c1 + 4));
            return ret ?: -EIO;
        }
    }
    branch = readl(c1 + 8);
    writel(branch | BIT(0), c1 + 8);
    dev_info(dev, "PBAM00_CPU_BOOT_CLOCK: c0=%08x c1=%08x branch=%08x aux=%lu rate=400000000; source vote retained\n",
            readl(c0 + 4), readl(c1 + 4), readl(c1 + 8), clk_get_rate(aux));
    return 0;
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
