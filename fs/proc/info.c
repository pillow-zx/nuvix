#include <nuvix/errno.h>
#include <nuvix/fdtable.h>
#include <nuvix/path.h>
#include <nuvix/proc.h>
#include <nuvix/resource.h>
#include <nuvix/string.h>
#include <nuvix/task.h>
#include "proc.h"

static const char *procfs_task_state(unsigned int state)
{
    switch (state) {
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

static const char *procfs_process_state(struct task *leader,
                                        unsigned int *threads)
{
    struct proc *proc = leader->proc;
    struct task *task;
    unsigned int state;

    spin_lock(&proc->lock);
    state =
        list_empty(&leader->thread) ? TASK_ZOMBIE : READ_ONCE(leader->state);
    *threads = 0;
    for_each_thread (proc, task) {
        ++*threads;
        if (state == TASK_ZOMBIE)
            state = READ_ONCE(task->state);
    }
    spin_unlock(&proc->lock);
    return procfs_task_state(state);
}

static void procfs_status_signals(struct procfs_buf *buf, struct task *task)
{
    struct proc *proc = task->proc;
    struct sighand *sighand;
    sigset_t pending, shared, blocked;
    sigset_t ignored = 0, caught = 0;

    spin_lock(&proc->lock);
    pending = task->pending.signal;
    shared = proc->pending.signal;
    blocked = task->blocked;
    sighand = task->sighand;
    spin_lock(&sighand->lock);
    for (unsigned int sig = 1; sig <= SIG_MAX; ++sig) {
        sighandler_t handler = sighand->actions[sig - 1].sa_handler;

        if (handler == SIG_IGN)
            ignored |= sigmask(sig);
        else if (handler != SIG_DFL)
            caught |= sigmask(sig);
    }
    spin_unlock(&sighand->lock);
    spin_unlock(&proc->lock);

    procfs_printf(buf, "SigPnd:\t%016lx\n", pending);
    procfs_printf(buf, "ShdPnd:\t%016lx\n", shared);
    procfs_printf(buf, "SigBlk:\t%016lx\n", blocked);
    procfs_printf(buf, "SigIgn:\t%016lx\n", ignored);
    procfs_printf(buf, "SigCgt:\t%016lx\n", caught);
}

int procfs_pid_status(struct procfs_buf *buf, struct task *task)
{
    pid_t nr = proc_pid(task->proc);
    unsigned int threads, maxfds = 0;
    const char *state;
    int umask = -1;

    if (!nr)
        return -ESRCH;
    spin_lock(&task->lock);
    if (task->fs)
        umask = READ_ONCE(task->fs->umask);
    if (task->fdtable)
        maxfds = fdtable_max_fds(task->fdtable);
    spin_unlock(&task->lock);

    state = procfs_process_state(task, &threads);
    procfs_puts(buf, "Name:\t");
    procfs_task_name(buf, task, true);
    procfs_putc(buf, '\n');
    if (umask >= 0)
        procfs_printf(buf, "Umask:\t%04o\n", (unsigned int)umask);
    procfs_printf(buf, "State:\t%s\n", state);
    procfs_printf(buf, "Tgid:\t%d\n", nr);
    procfs_printf(buf, "Pid:\t%d\n", nr);
    procfs_printf(buf, "PPid:\t%d\n", proc_ppid(task->proc));
    procfs_puts(buf, "Uid:\t0\t0\t0\t0\n");
    procfs_puts(buf, "Gid:\t0\t0\t0\t0\n");
    procfs_printf(buf, "FDSize:\t%u\n", maxfds);
    procfs_printf(buf, "Threads:\t%u\n", threads);
    procfs_status_signals(buf, task);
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
