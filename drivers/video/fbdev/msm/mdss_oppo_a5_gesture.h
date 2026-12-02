// SPDX-License-Identifier: GPL-2.0-only
#ifndef _MDSS_OPPO_A5_GESTURE_H
#define _MDSS_OPPO_A5_GESTURE_H
#include <linux/kernel.h>
#include <linux/of.h>

/* The PBAM00 incell touch controller shares the panel power/reset domain. */
static inline bool mdss_oppo_a5_panel(void)
{
#if IS_ENABLED(CONFIG_MACH_OPPO_A5)
	u32 project;
	return of_machine_is_compatible("qcom,qrd") &&
		!of_property_read_u32_index(of_root, "qcom,board-id", 2, &project) &&
		project == 18031;
#else
	return false;
#endif
}

static inline bool mdss_oppo_a5_gesture_active(void)
{
#if IS_ENABLED(CONFIG_MACH_OPPO_A5) && IS_ENABLED(CONFIG_TOUCHPANEL_SAMSUNG_S6D7AT0)
	extern int tp_gesture_enable_flag(void);
	return mdss_oppo_a5_panel() && system_state == SYSTEM_RUNNING &&
		tp_gesture_enable_flag();
#else
	return false;
#endif
}
#endif
