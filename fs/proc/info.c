#include <nuvix/errno.h>
#include <nuvix/proc.h>
#include <nuvix/resource.h>
#include <nuvix/string.h>
#include <nuvix/task.h>
#include "proc.h"

static const char *procfs_task_state(struct task *task)
{
    switch (READ_ONCE(task->state)) {
    case TASK_INTERRUPTIBLE:
        return "S (sleeping)";
    case TASK_UNINTERRUPTIBLE:
    case TASK_KILLABLE:
        return "D (disk sleep)";
    case TASK_STOPPED:
        return "T (stopped)";
    case TASK_ZOMBIE:
        return "Z (zombie)";
    default:
        return "R (running)";
    }
}

static void procfs_task_name(struct procfs_buf *buf, struct task *task,
                             bool escape)
{
    char name[TASK_NAME_LEN];

    spin_lock(&task->lock);
    memcpy(name, task->name, sizeof(name));
    spin_unlock(&task->lock);

    if (!escape) {
        procfs_puts(buf, name);
        return;
    }
    for (const char *p = name; *p; ++p) {
        if (*p == '\n' || *p == '\\')
            procfs_putc(buf, '\\');
        procfs_putc(buf, *p == '\n' ? 'n' : *p);
    }
}

static struct task *procfs_state_task(struct task *leader)
{
    struct proc *proc = leader->proc;
    struct task *task = leader;
    struct task *thread;

    spin_lock(&proc->lock);
    if (list_empty(&leader->thread) ||
        READ_ONCE(leader->state) == TASK_ZOMBIE) {
        for_each_thread (proc, thread) {
            if (READ_ONCE(thread->state) != TASK_ZOMBIE) {
                task = thread;
                break;
            }
        }
    }
    task_get(task);
    spin_unlock(&proc->lock);
    return task;
}

int procfs_pid_status(struct procfs_buf *buf, struct task *task)
{
    struct task *state_task __free(task_put) = procfs_state_task(task);
    pid_t nr = proc_pid(task->proc);

    if (!nr)
        return -ESRCH;
    procfs_puts(buf, "Name:\t");
    procfs_task_name(buf, task, true);
    procfs_putc(buf, '\n');
    procfs_printf(buf, "State:\t%s\n", procfs_task_state(state_task));
    procfs_printf(buf, "Pid:\t%d\n", nr);
    procfs_printf(buf, "PPid:\t%d\n", proc_ppid(task->proc));
    return 0;
}

int procfs_pid_comm(struct procfs_buf *buf, struct task *task)
{
    procfs_task_name(buf, task, false);
    procfs_putc(buf, '\n');
    return 0;
}

static const struct {
    const char *name;
    const char *unit;
} limit_names[RLIM_NLIMITS] = {
    [RLIMIT_CPU] = {"Max cpu time", "seconds"},
    [RLIMIT_FSIZE] = {"Max file size", "bytes"},
    [RLIMIT_DATA] = {"Max data size", "bytes"},
    [RLIMIT_STACK] = {"Max stack size", "bytes"},
    [RLIMIT_CORE] = {"Max core file size", "bytes"},
    [RLIMIT_RSS] = {"Max resident set", "bytes"},
    [RLIMIT_NPROC] = {"Max processes", "processes"},
    [RLIMIT_NOFILE] = {"Max open files", "files"},
    [RLIMIT_MEMLOCK] = {"Max locked memory", "bytes"},
    [RLIMIT_AS] = {"Max address space", "bytes"},
    [RLIMIT_LOCKS] = {"Max file locks", "locks"},
    [RLIMIT_SIGPENDING] = {"Max pending signals", "signals"},
    [RLIMIT_MSGQUEUE] = {"Max msgqueue size", "bytes"},
    [RLIMIT_NICE] = {"Max nice priority", NULL},
    [RLIMIT_RTPRIO] = {"Max realtime priority", NULL},
    [RLIMIT_RTTIME] = {"Max realtime timeout", "us"},
};

static void procfs_limit_value(struct procfs_buf *buf, rlim_t value)
{
    if (value == RLIM64_INFINITY)
        procfs_printf(buf, "%-20s ", "unlimited");
    else
        procfs_printf(buf, "%-20llu ", (unsigned long long)value);
}

int procfs_pid_limits(struct procfs_buf *buf, struct task *task)
{
    struct proc *proc = task->proc;
    struct rlimit64 limits[RLIM_NLIMITS];

    spin_lock(&proc->lock);
    memcpy(limits, proc->rlim, sizeof(limits));
    spin_unlock(&proc->lock);

    procfs_printf(buf, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit",
                  "Hard Limit", "Units");
    for (unsigned int i = 0; i < RLIM_NLIMITS; ++i) {
        procfs_printf(buf, "%-25s ", limit_names[i].name);
        procfs_limit_value(buf, limits[i].rlim_cur);
        procfs_limit_value(buf, limits[i].rlim_max);
        if (limit_names[i].unit)
            procfs_printf(buf, "%-10s", limit_names[i].unit);
        procfs_putc(buf, '\n');
    }
    return 0;
}
