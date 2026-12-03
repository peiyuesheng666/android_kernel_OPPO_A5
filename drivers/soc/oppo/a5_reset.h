/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPPO_A5_RESET_H
#define _OPPO_A5_RESET_H
#include <linux/types.h>
/* Process context only; failure must keep the boot deadline armed. */
int a5_reset_set_boot_completed(void);
#ifdef CONFIG_OPPO_A5_BOOTGUARD
bool a5_reset_is_ready(void);
#else
static inline bool a5_reset_is_ready(void) { return false; }
#endif
#endif
