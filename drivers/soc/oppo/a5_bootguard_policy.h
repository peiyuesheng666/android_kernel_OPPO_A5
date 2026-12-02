/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _A5_BOOTGUARD_POLICY_H
#define _A5_BOOTGUARD_POLICY_H
#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#else
#include <stdbool.h>
#include <errno.h>
#endif
/* Used by the actual A5 thread and the host-only boundary/race fixtures. */
enum a5bg_action { A5BG_STOP, A5BG_WAIT, A5BG_PREPARE, A5BG_CLAIM,
	A5BG_RETRY, A5BG_ABORT, A5BG_RESTART };
static inline enum a5bg_action a5bg_before_claim(unsigned int seconds,
		bool normal_boot, bool completed, bool prepared,
		unsigned long long boottime_ns)
{
	if (!normal_boot || seconds < 30 || seconds > 600 || completed)
		return A5BG_STOP;
	if (boottime_ns < (unsigned long long)seconds * 1000000000ULL)
		return A5BG_WAIT;
	return prepared ? A5BG_CLAIM : A5BG_PREPARE;
}
static inline bool a5bg_accept_completion(bool claimed)
{
	return !claimed;
}
static inline enum a5bg_action a5bg_after_claim(int commit_status)
{
	if (commit_status == -ESHUTDOWN)
		return A5BG_ABORT;
	return commit_status ? A5BG_RETRY : A5BG_RESTART;
}
#endif
