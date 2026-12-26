// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/of.h>

/* Stock A5 LK replaces the root compatible list with its QRD overlay ID. */
static char a5_compatible[] = "oppo,pbam00\0qcom,sdm450\0qcom,qrd";
static struct property a5_compatible_prop = {
	.name = "compatible",
	.value = a5_compatible,
	.length = sizeof(a5_compatible),
};

static int __init a5_restore_lk_identity(void)
{
	static const char * const panels[] = {
		"oppo,a5-boe-lsi7at0",
		"oppo,a5-tianma-nt36525",
	};
	struct device_node *panel;
	u32 board[3], msm[2];
	bool active = false;
	int i, ret;

	if (of_property_count_strings(of_root, "compatible") != 1 ||
	    !of_machine_is_compatible("qcom,qrd"))
		return 0;
	if (of_property_read_u32_array(of_root, "qcom,msm-id", msm, 2) ||
	    of_property_read_u32_array(of_root, "qcom,board-id", board, 3) ||
	    msm[0] != 338 || board[0] != 11 || board[1] != 1 || board[2] != 18031)
		return 0;
	for (i = 0; i < ARRAY_SIZE(panels) && !active; i++) {
		panel = of_find_compatible_node(NULL, NULL, panels[i]);
		active = panel && of_device_is_available(panel);
		of_node_put(panel);
	}
	if (!active)
		return 0;

	ret = of_update_property(of_root, &a5_compatible_prop);
	if (!ret)
		pr_info("PBAM00: restored SDM450 root compatible after LK fixup\n");
	return ret;
}
early_initcall(a5_restore_lk_identity);
