#include <nuvix/proc.h>
#include <nuvix/pgrp.h>
#include <nuvix/fdtable.h>
#include <nuvix/completion.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/sched.h>
#include <nuvix/alloc.h>
#include <nuvix/task.h>
#include <nuvix/syscall.h>
#include <asm/trap.h>
#include "internal.h"

DEFINE_SPINLOCK(proctree_lock);

struct proc *proc_find(pid_t nr)
{
    struct pid *pid;
    struct proc *proc;

    spin_lock(&proctree_lock);
    pid = pid_find_locked(nr);
    proc = pid ? pid->proc : NULL;
    if (proc)
        proc_get(proc);
    spin_unlock(&proctree_lock);
    return proc;
}

pid_t proc_pid(const struct proc *proc)
{
    pid_t nr;

    spin_lock(&proctree_lock);
    nr = proc->pid ? proc->pid->nr : 0;
    spin_unlock(&proctree_lock);
    return nr;
}

pid_t proc_ppid(const struct proc *proc)
{
    pid_t nr = 0;

    spin_lock(&proctree_lock);
    if (proc->pid && proc->parent)
        nr = proc->parent->pid->nr;
    spin_unlock(&proctree_lock);
    return nr;
}

DEFINE_SYSCALL(getpid)
{
    return proc_pid(current->proc);
}

DEFINE_SYSCALL(getppid)
{
    return proc_ppid(current->proc);
}

struct task *proc_replace_leader(struct task *task)
{
    struct task *old;
    struct pid *tid;

    assert_spin_locked(&task->proc->lock);
    spin_lock(&proctree_lock);
    old = task->proc->leader;
    tid = task->tid;
    tid->task = NULL;
    task->tid = move(old->tid);
    task->tid->task = task;
    task->proc->leader = task;
    pid_release_locked(tid);
    spin_unlock(&proctree_lock);
    return old;
}

void proc_reparent(struct proc *proc, struct proc *parent)
{
    spin_lock(&proctree_lock);
    list_del_init(&proc->sibling);
    proc->parent = parent;
    if (parent)
        list_add_tail(&proc->sibling, &parent->children);
    spin_unlock(&proctree_lock);
}

static void proc_init_rlim(struct proc *proc)
{
    for (unsigned int i = 0; i < RLIM_NLIMITS; ++i)
        proc->rlim[i] = (struct rlimit64){RLIM64_INFINITY, RLIM64_INFINITY};
    proc->rlim[RLIMIT_STACK] = (struct rlimit64){USTACK_SIZE, RLIM64_INFINITY};
    proc->rlim[RLIMIT_CORE] = (struct rlimit64){0, RLIM64_INFINITY};
    proc->rlim[RLIMIT_NPROC] = (struct rlimit64){PID_MAX, PID_MAX};
    proc->rlim[RLIMIT_NOFILE] =
        (struct rlimit64){NR_OPEN_RLIMIT, NR_OPEN_RLIMIT};
    proc->rlim[RLIMIT_MEMLOCK] = (struct rlimit64){64 * 1024, 64 * 1024};
    proc->rlim[RLIMIT_SIGPENDING] = (struct rlimit64){64, 64};
    proc->rlim[RLIMIT_MSGQUEUE] = (struct rlimit64){819200, 819200};
    proc->rlim[RLIMIT_NICE] = (struct rlimit64){0, 0};
    proc->rlim[RLIMIT_RTPRIO] = (struct rlimit64){0, 0};
}

struct proc *proc_alloc(struct task *leader)
{
    struct proc *proc = kmalloc(sizeof(*proc), ALLOC_WAIT | ALLOC_ZERO);

    if (!proc)
        return NULL;
    proc->leader = leader;
    refcount_set(&proc->refs, 1);
    spin_lock_init(&proc->lock);
    atomic_set(&proc->state, PROC_NORMAL);
    INIT_LIST_HEAD(&proc->threads);
    INIT_LIST_HEAD(&proc->pending.list);
    INIT_LIST_HEAD(&proc->children);
    INIT_LIST_HEAD(&proc->sibling);
    proc_init_rlim(proc);
    proc_itreal_init(proc);
    return proc;
}

void proc_get(struct proc *proc)
{
    refcount_inc(&proc->refs);
}

void proc_put(struct proc *proc)
{
    if (!proc || !refcount_dec_and_test(&proc->refs))
        return;
    flush_sigpending(&proc->pending, ~(sigset_t)0);
    kfree(proc);
}

bool proc_finish_stop_locked(struct task *task)
{
    struct proc *proc = task->proc;

    assert_spin_locked(&proc->lock);
    if (!task_test_flag(task, TF_STOPPENDING))
        return false;
    task_clear_flag(task, TF_STOPPENDING);
    if (WARN(!proc->remaining, "pending stop requires a remaining thread\n"))
        return false;
    return --proc->remaining == 0;
}

static int publish_thread(struct task *task)
{
    struct proc *proc = task->proc;
    struct pid *pid = task->tid;
    int ret = 0;

    spin_lock(&proctree_lock);
    if (task == proc->leader) {
        proc->pid = pid;
        ret = pgrp_inherit_locked(proc);
        if (ret) {
            proc->pid = NULL;
            goto out;
        }
        pid->proc = proc;
    }
    pid->task = task;
    pid_publish_locked(pid);
out:
    spin_unlock(&proctree_lock);
    return ret;
}

int proc_add_thread(struct task *task)
{
    struct proc *proc = task->proc;
    int ret;

    spin_lock(&proc->lock);
    if (atomic_read(&proc->state) == PROC_EXITING || proc->done) {
        spin_unlock(&proc->lock);
        return -EINTR;
    }
    if (atomic_read(&proc->state) == PROC_STOPPING) {
        task_set_flag(task, TF_STOPPENDING);
        ++proc->remaining;
    }
    list_add_tail(&task->thread, &proc->threads);
    ret = publish_thread(task);
    if (ret)
        list_del_init(&task->thread);
    else
        recalc_sigpending(task);
    spin_unlock(&proc->lock);
    return ret;
}

bool proc_remove_thread(struct task *task)
{
    struct proc *proc = task->proc;
    bool empty;

    spin_lock(&proc->lock);
    proc->utime += READ_ONCE(task->utime);
    proc->stime += READ_ONCE(task->stime);
    list_del_init(&task->thread);
    empty = list_empty(&proc->threads);
    if (empty && atomic_read(&proc->state) != PROC_EXITING)
        proc->status = task->exit;
    if (proc->done && list_is_singular(&proc->threads))
        complete(proc->done);
    spin_unlock(&proc->lock);
    return empty;
}
