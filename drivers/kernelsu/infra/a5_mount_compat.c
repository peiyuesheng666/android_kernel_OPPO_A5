/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/nsproxy.h>
#include <linux/security.h>
#include "a5_mount_compat.h"
#include "infra/symbol_resolver.h"
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
/* Compile against the actual A5 private structure, never a guessed layout. */
#include "../../../fs/mount.h"

int ksu_path_umount_compat(struct path *path, int flags)
{
    struct mount *mnt = real_mount(path->mnt);
    int (*unmount_fn)(struct mount *, int);
    void (*put_fn)(struct mount *);
    int ret = -EINVAL;
    unmount_fn = ksu_resolve_symbol_for_functable_hook("do_umount");
    put_fn = ksu_resolve_symbol_for_functable_hook("mntput_no_expire");
    if (!unmount_fn || !put_fn) {
        path_put(path);
        return -ENOENT;
    }
    /* Exact preconditions of this target's ksys_umount(), after path lookup. */
    if (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) goto out;
    ret = -EPERM;
    if (!ns_capable(current->nsproxy->mnt_ns->user_ns, CAP_SYS_ADMIN)) goto out;
    ret = -EINVAL;
    if (path->dentry != path->mnt->mnt_root || mnt->mnt_ns != current->nsproxy->mnt_ns ||
        (mnt->mnt.mnt_flags & MNT_LOCKED)) goto out;
    ret = -EPERM;
    if ((flags & MNT_FORCE) && !capable(CAP_SYS_ADMIN)) goto out;
    ret = unmount_fn(mnt, flags);
out:
    dput(path->dentry);
    put_fn(mnt);
    return ret;
}

int ksu_make_path_private_compat(struct path *path)
{
    int (*change_type_fn)(struct path *, int);
    int ret;
    /* Same LSM and namespace capability checks as do_mount() for propagation. */
    ret = security_sb_mount(NULL, path, NULL, MS_PRIVATE | MS_REC, NULL);
    if (ret) return ret;
    if (!ns_capable(current->nsproxy->mnt_ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    change_type_fn = ksu_resolve_symbol_for_functable_hook("do_change_type");
    if (!change_type_fn) return -ENOENT;
    return change_type_fn(path, MS_PRIVATE | MS_REC);
}
#endif
