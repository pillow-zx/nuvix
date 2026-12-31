#ifndef _NUVIX_PROC_H
#define _NUVIX_PROC_H

#include <nuvix/atomic.h>
#include <nuvix/list.h>
#include <nuvix/pid.h>
#include <nuvix/refcount.h>
#include <nuvix/resource.h>
#include <nuvix/signal.h>
#include <nuvix/spinlock.h>
#include <nuvix/timer.h>
#include <nuvix/workqueue.h>

extern spinlock_t proctree_lock;

enum proc_state {
    PROC_NORMAL,
    PROC_STOPPING,
    PROC_EXITING,
};

struct proc {
    refcount_t refs;
    spinlock_t lock;
    struct list_head threads;
    atomic_t state;
    int status;
    struct completion *done;
    struct pid *pid;
    struct pgrp *pgrp;
    struct list_head node;
    struct tty *tty;

    int sigstop;
    unsigned int remaining;
    struct sigpending pending;

    struct task *leader;
    struct proc *parent;
    struct list_head children;
    struct list_head sibling;

    uint64_t utime;
    uint64_t stime;
    uint64_t cutime;
    uint64_t cstime;
    struct rlimit64 rlim[RLIM_NLIMITS];

    struct timer itreal;
    struct work itreal_work;
    uint64_t itreal_incr;
};

static inline rlim_t proc_rlimit(const struct proc *proc,
                                   unsigned int resource)
{
    return READ_ONCE(proc->rlim[resource].rlim_cur);
}

pid_t proc_pid(const struct proc *proc);
pid_t proc_ppid(const struct proc *proc);

#define for_each_thread(proc, task)                                            \
    list_for_each_entry (task, &(proc)->threads, thread)

#endif
