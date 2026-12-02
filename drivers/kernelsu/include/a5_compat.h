/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KSU_A5_COMPAT_H
#define __KSU_A5_COMPAT_H
#include <linux/version.h>
#include <linux/task_work.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 8, 0)
/* task_work_add(..., bool notify): true schedules work on return to userspace. */
#ifndef TWA_RESUME
#define TWA_RESUME true
#endif
#endif
#endif
