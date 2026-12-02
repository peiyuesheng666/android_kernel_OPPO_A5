/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KSU_A5_MOUNT_COMPAT_H
#define __KSU_A5_MOUNT_COMPAT_H
#include <linux/path.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
int ksu_path_umount_compat(struct path *path, int flags);
int ksu_make_path_private_compat(struct path *path);
#else
extern int path_umount(struct path *path, int flags);
extern int path_mount(const char *, struct path *, const char *, unsigned long, void *);
static inline int ksu_path_umount_compat(struct path *path, int flags) { return path_umount(path, flags); }
static inline int ksu_make_path_private_compat(struct path *path)
{ return path_mount(NULL, path, NULL, MS_PRIVATE | MS_REC, NULL); }
#endif
#endif
