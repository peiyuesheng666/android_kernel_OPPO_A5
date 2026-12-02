/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KSU_POLICY_COMPAT_H
#define __KSU_POLICY_COMPAT_H
#include <linux/err.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/flex_array.h>
#include "security.h"
#include "ss/services.h"
#ifdef KSU_SELINUX_LEGACY_SS
#define symtab_search(s, name) hashtab_search((s)->table, name)
/* Nova-owned transaction/view. This never overlays the kernel's selinux_ss. */
struct selinux_policy {
    struct policydb policydb;
    struct sidtab *sidtab;
    u32 latest_granting;
    struct selinux_map map;
};
extern struct mutex ksu_policy_mutex;
#define KSU_POLICY_MUTEX ksu_policy_mutex
struct selinux_policy *ksu_policy_snapshot(void);
int ksu_policy_publish(struct selinux_policy *old, struct selinux_policy *new);
void ksu_policy_drop_snapshot(struct selinux_policy *pol);
static inline struct policydb *ksu_policy_old_db(struct selinux_policy *pol)
{
    return &selinux_state.ss->policydb;
}
static inline void ksu_policy_read_lock(void) { read_lock(&selinux_state.ss->policy_rwlock); }
static inline void ksu_policy_read_unlock(void) { read_unlock(&selinux_state.ss->policy_rwlock); }
static inline struct selinux_policy *ksu_policy_live_view(struct selinux_policy *view)
{
    view->policydb = selinux_state.ss->policydb;
    view->sidtab = selinux_state.ss->sidtab;
    view->latest_granting = selinux_state.ss->latest_granting;
    view->map = selinux_state.ss->map;
    return view;
}
static inline struct type_datum *ksu_policy_type(struct policydb *p, u32 i)
{ return flex_array_get_ptr(p->type_val_to_struct_array, i); }
static inline struct ebitmap *ksu_policy_attrs(struct policydb *p, u32 i)
{ return flex_array_get(p->type_attr_map_array, i); }
#define KSU_STATUS_STATE (selinux_state.ss)
#else
#define KSU_POLICY_MUTEX selinux_state.policy_mutex
static inline struct selinux_policy *ksu_policy_snapshot(void)
{ return rcu_dereference_protected(selinux_state.policy, lockdep_is_held(&KSU_POLICY_MUTEX)); }
static inline void ksu_policy_drop_snapshot(struct selinux_policy *pol) { }
static inline struct policydb *ksu_policy_old_db(struct selinux_policy *pol) { return &pol->policydb; }
static inline void ksu_policy_read_lock(void) { rcu_read_lock(); }
static inline void ksu_policy_read_unlock(void) { rcu_read_unlock(); }
static inline struct selinux_policy *ksu_policy_live_view(struct selinux_policy *view)
{ return rcu_dereference(selinux_state.policy); }
static inline struct type_datum *ksu_policy_type(struct policydb *p, u32 i) { return p->type_val_to_struct[i]; }
static inline struct ebitmap *ksu_policy_attrs(struct policydb *p, u32 i) { return &p->type_attr_map_array[i]; }
#define KSU_STATUS_STATE (&selinux_state)
#endif
#endif
