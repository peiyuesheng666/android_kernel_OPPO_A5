// SPDX-License-Identifier: GPL-2.0-only
/* PBAM00 boot-only observation of PID 1 execution and terminal paths.
 * No execution/LSM replacement hooks. Enabled only by the LK diagnostic profile.
 */
#include <linux/atomic.h>
#include <linux/binfmts.h>
#include <linux/init.h>
#include <linux/kprobes.h>
#include <linux/sched.h>
#include <trace/events/sched.h>
#include "a5_bootguard.h"

static atomic_t a5_exec_events = ATOMIC_INIT(0);

static bool a5_exec_observe(void)
{
    return task_pid_nr(current) == 1 && a5_bootguard_is_armed() &&
           atomic_inc_return(&a5_exec_events) <= 256;
}

static int a5_exec_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    if (!a5_exec_observe())
        return 1;
    pr_notice("A5EXEC: enter %s comm=%s\n",
              get_kretprobe(instance)->kp.symbol_name, current->comm);
    a5_bootlog_kick();
    return 0;
}

static int a5_exec_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    pr_notice("A5EXEC: leave %s result=%ld comm=%s\n",
              get_kretprobe(instance)->kp.symbol_name,
              (long)regs_return_value(regs), current->comm);
    a5_bootlog_kick();
    return 0;
}

#define A5_EXEC_PROBE(symbol) { .kp.symbol_name = symbol, .maxactive = 8, \
    .entry_handler = a5_exec_enter, .handler = a5_exec_return }
static struct kretprobe a5_exec_probes[] = {
    A5_EXEC_PROBE("ksu_hook_execve_common"),
    A5_EXEC_PROBE("ksu_execveat_hook_ksud"),
    A5_EXEC_PROBE("ksu_sulog_capture_root_execve"),
    A5_EXEC_PROBE("ksu_handle_execveat_sucompat"),
    A5_EXEC_PROBE("bprm_execve"),
    A5_EXEC_PROBE("security_bprm_creds_for_exec"),
    A5_EXEC_PROBE("security_bprm_creds_from_file"),
    A5_EXEC_PROBE("security_bprm_check"),
    A5_EXEC_PROBE("begin_new_exec"),
    A5_EXEC_PROBE("selinux_bprm_committing_creds"),
    A5_EXEC_PROBE("selinux_bprm_committed_creds"),
};

static int a5_terminal_enter(struct kprobe *probe, struct pt_regs *regs)
{
    if (a5_exec_observe()) {
        pr_emerg("A5EXEC: terminal %s arg0=0x%lx comm=%s\n",
                 probe->symbol_name, regs_get_kernel_argument(regs, 0), current->comm);
        a5_bootlog_kick();
    }
    return 0;
}
static struct kprobe a5_terminal_probes[] = {
    { .symbol_name = "do_exit", .pre_handler = a5_terminal_enter },
    { .symbol_name = "do_group_exit", .pre_handler = a5_terminal_enter },
    { .symbol_name = "force_fatal_sig", .pre_handler = a5_terminal_enter },
    { .symbol_name = "kernel_restart", .pre_handler = a5_terminal_enter },
    { .symbol_name = "vpanic", .pre_handler = a5_terminal_enter },
};

static void a5_exec_committed(void *unused, struct task_struct *task,
                              pid_t old_pid, struct linux_binprm *bprm)
{
    if (a5_exec_observe()) {
        pr_notice("A5EXEC: committed filename=%s comm=%s\n", bprm->filename, task->comm);
        a5_bootlog_kick();
    }
}

static int __init a5_exec_trace_init(void)
{
    int i, ret;

    if (!a5_diagnostics_present() || !a5_bootguard_is_armed())
        return 0;
    for (i = 0; i < ARRAY_SIZE(a5_exec_probes); i++) {
        ret = register_kretprobe(&a5_exec_probes[i]);
        if (ret)
            pr_err("A5EXEC: probe %s unavailable: %d\n",
                   a5_exec_probes[i].kp.symbol_name, ret);
    }
    for (i = 0; i < ARRAY_SIZE(a5_terminal_probes); i++) {
        ret = register_kprobe(&a5_terminal_probes[i]);
        if (ret)
            pr_err("A5EXEC: probe %s unavailable: %d\n",
                   a5_terminal_probes[i].symbol_name, ret);
    }
    ret = register_trace_sched_process_exec(a5_exec_committed, NULL);
    if (ret)
        pr_err("A5EXEC: exec-commit trace unavailable: %d\n", ret);
    pr_notice("A5EXEC: PID 1 execution observation armed (256-entry limit)\n");
    return 0;
}
late_initcall(a5_exec_trace_init);
