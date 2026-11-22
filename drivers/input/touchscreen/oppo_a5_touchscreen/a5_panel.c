// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 BOE panel selection, derived from AX5 touch.c.
 * Only the BOE LSI7AT0 / S6D7AT0 combination is enabled in this build.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include "touchpanel_common.h"

bool tp_judge_ic_match(char *name)
{
 return !strcmp(name, "sec-s6d7at0") &&
        strstr(saved_command_line, "boe_lsi7at0");
}

int tp_util_get_vendor(struct hw_resource *res, struct panel_info *panel)
{
 if (!strstr(saved_command_line, "boe_lsi7at0"))
  return -ENODEV;
 panel->tp_type = TP_BOE;
 strcpy(panel->manufacture_info.manufacture, "BOE");
 snprintf(panel->fw_name, MAX_FW_NAME_LENGTH,
          "tp/18031/FW_%s_BOE.img", panel->chip_name);
 panel->test_limit_name = kasprintf(GFP_KERNEL,
          "tp/18031/LIMIT_%s_BOE.img", panel->chip_name);
 panel->manufacture_info.fw_path = panel->fw_name;
 return 0;
}
