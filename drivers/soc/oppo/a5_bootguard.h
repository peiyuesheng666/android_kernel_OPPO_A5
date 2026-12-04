/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPPO_A5_BOOTGUARD_H
#define _OPPO_A5_BOOTGUARD_H
#include <linux/of.h>
/* The board's dedicated diagnostic node survives firmware root fixups. */
static inline bool a5_diagnostics_present(void)
{
	struct device_node *np;
	bool present;

	np = of_find_compatible_node(NULL, NULL, "oppo,pbam00-bootguard");
	if (!np)
		return false;
	present = of_device_is_available(np);
	of_node_put(np);
	return present;
}
#ifdef CONFIG_OPPO_A5_BOOTGUARD
bool a5_bootguard_is_armed(void);
#else
static inline bool a5_bootguard_is_armed(void) { return false; }
#endif
void a5_bootguard_reset_ready(void);
int a5_bootlog_commit(void);
void a5_bootlog_kick(void);
void a5_cache_trace_deadline(unsigned int seconds);
#endif
