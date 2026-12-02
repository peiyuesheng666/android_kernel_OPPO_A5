/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include "policy_compat.h"
#include "sepolicy.h"
#ifdef KSU_SELINUX_LEGACY_SS
DEFINE_MUTEX(ksu_policy_mutex);

struct selinux_policy *ksu_policy_snapshot(void)
{
    struct selinux_ss *ss = selinux_state.ss;
    struct selinux_policy *pol;
    struct policy_file fp;
    void *data;
    size_t capacity, len;
    int ret, tries;
    if (!selinux_initialized(&selinux_state))
        return ERR_PTR(-EINVAL);
    pol = kzalloc(sizeof(*pol), GFP_KERNEL);
    if (!pol)
        return ERR_PTR(-ENOMEM);
    for (tries = 0; tries < 3; tries++) {
        read_lock(&ss->policy_rwlock);
        capacity = ss->policydb.len + (size_t)ss->policydb.p_types.nprim * 12;
        read_unlock(&ss->policy_rwlock);
        data = vmalloc(capacity);
        if (!data) { ret = -ENOMEM; goto fail; }
        fp.data = data;
        fp.len = capacity;
        /* Same non-sleeping serializer and lock as security_read_policy(). */
        read_lock(&ss->policy_rwlock);
        ret = policydb_write(&ss->policydb, &fp);
        pol->sidtab = ss->sidtab;
        pol->latest_granting = ss->latest_granting;
        pol->map = ss->map;
        len = capacity - fp.len;
        if (!ret && len >= 24) {
            __le32 *config = (__le32 *)((char *)data + 20);
            u32 flags = le32_to_cpu(*config);
            if (ss->policydb.android_netlink_route)
                flags |= POLICYDB_CONFIG_ANDROID_NETLINK_ROUTE;
            if (ss->policydb.android_netlink_getneigh)
                flags |= POLICYDB_CONFIG_ANDROID_NETLINK_GETNEIGH;
            *config = cpu_to_le32(flags);
        }
        read_unlock(&ss->policy_rwlock);
        if (!ret) {
            fp.data = data;
            fp.len = len;
            ret = policydb_read(&pol->policydb, &fp);
            vfree(data);
            if (ret) goto fail;
            pol->policydb.len = len;
            return pol;
        }
        vfree(data);
    }
fail:
    kfree(pol);
    return ERR_PTR(ret);
}

int ksu_policy_publish(struct selinux_policy *old, struct selinux_policy *new)
{
    struct selinux_ss *ss = selinux_state.ss;
    struct policydb retired;
    /* A real policy load may race the sleeping copy/edit phase. Reject it. */
    write_lock_irq(&ss->policy_rwlock);
    if (ss->sidtab != old->sidtab || ss->latest_granting != old->latest_granting) {
        write_unlock_irq(&ss->policy_rwlock);
        return -EAGAIN;
    }
    retired = ss->policydb;
    ss->policydb = new->policydb;
    ss->latest_granting = new->latest_granting;
    ksu_retarget_original_types(&new->policydb, &ss->policydb);
    write_unlock_irq(&ss->policy_rwlock);
    /* Every kernel policy reader holds this same rwlock, so retired is free. */
    policydb_destroy(&retired);
    memset(&new->policydb, 0, sizeof(new->policydb));
    kfree(new);
    return 0;
}

void ksu_policy_drop_snapshot(struct selinux_policy *pol)
{
    if (!IS_ERR_OR_NULL(pol))
        ksu_destroy_sepolicy(pol);
}
#endif
