// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 boot-only observation of initial SELinux filesystem labeling.
 * No policy changes or replacement hooks. The LK diagnostic profile enables it.
 */
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/kprobes.h>
#include <linux/of.h>
#include <linux/sched.h>
#include "a5_bootguard.h"

struct a5_policy_call {
    const char *type;
    struct super_block *sb;
};

static int a5_policy_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct a5_policy_call *call = (void *)instance->data;
    struct super_block *sb;

    if (task_pid_nr(current) != 1 || !a5_bootguard_is_armed())
        return 1;
    sb = (void *)regs_get_kernel_argument(regs, 0);
    call->sb = sb;
    call->type = sb->s_type->name;
    pr_notice("A5SELINUX: enter %s fs=%s id=%s\n",
              get_kretprobe(instance)->kp.symbol_name, call->type, sb->s_id);
    return 0;
}

static int a5_policy_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct a5_policy_call *call = (void *)instance->data;

    pr_notice("A5SELINUX: leave %s fs=%s id=%s\n",
              get_kretprobe(instance)->kp.symbol_name, call->type, call->sb->s_id);
    return 0;
}

static struct kretprobe a5_policy_probes[] = {
    { .kp.symbol_name = "delayed_superblock_init", .maxactive = 8,
      .entry_handler = a5_policy_enter, .handler = a5_policy_return,
      .data_size = sizeof(struct a5_policy_call) },
    { .kp.symbol_name = "sb_finish_set_opts", .maxactive = 8,
      .entry_handler = a5_policy_enter, .handler = a5_policy_return,
      .data_size = sizeof(struct a5_policy_call) },
};

static int __init a5_policy_trace_init(void)
{
    struct device_node *node;
    int i, ret;

    node = of_find_compatible_node(NULL, NULL, "oppo,pbam00-bootguard");
    if (!node)
        return 0;
    of_node_put(node);
    if (!a5_bootguard_is_armed())
        return 0;
    for (i = 0; i < ARRAY_SIZE(a5_policy_probes); i++) {
        ret = register_kretprobe(&a5_policy_probes[i]);
        if (ret) {
            pr_err("A5SELINUX: probe %s unavailable: %d\n",
                   a5_policy_probes[i].kp.symbol_name, ret);
            while (i--)
                unregister_kretprobe(&a5_policy_probes[i]);
            return ret;
        }
    }
    pr_notice("A5SELINUX: initial policy filesystem observation armed\n");
    return 0;
}
late_initcall(a5_policy_trace_init);
