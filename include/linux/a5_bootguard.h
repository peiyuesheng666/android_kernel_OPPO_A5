/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_A5_BOOTGUARD_H
#define _LINUX_A5_BOOTGUARD_H
#include <linux/kconfig.h>
#include <linux/types.h>
enum a5_ice_event {
	A5_ICE_SET, A5_ICE_RELEASE, A5_ICE_RESET, A5_ICE_CLOCK_OFF,
	A5_ICE_CMD, A5_ICE_EVENT_COUNT,
};
#if IS_REACHABLE(CONFIG_MACH_OPPO_A5)
int a5_bootlog_prepare_failure(void);
int a5_bootlog_commit(void);
void a5_guard_ice_event(enum a5_ice_event event);
void a5_guard_fde_provision(bool sdcc, bool ufs, bool wrapped, bool stock_pipe);
void a5_guard_fde_map(bool matches_stock, bool matches_baseline);
#else
static inline void a5_guard_ice_event(enum a5_ice_event event) {}
static inline void a5_guard_fde_provision(bool sdcc, bool ufs, bool wrapped, bool stock_pipe) {}
static inline void a5_guard_fde_map(bool matches_stock, bool matches_baseline) {}
#endif
#endif
