#include <nuvix/proc.h>
#include <nuvix/fdtable.h>
#include <nuvix/completion.h>
#include <nuvix/errno.h>
#include <nuvix/layout.h>
#include <nuvix/sched.h>
#include <nuvix/alloc.h>
#include <nuvix/task.h>
#include "internal.h"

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
    for (enum pid_type type = PIDTYPE_TGID; type < PIDTYPE_MAX; ++type)
        pid_put(proc->pids[type]);
    flush_sigpending(&proc->pending, ~(sigset_t)0);
    kfree(proc);
}

bool proc_finish_stop_locked(struct task *task)
{
    struct proc *proc = task->proc;

    assert_spin_locked(&proc->lock);
    if (!task_test_flag(task, TF_STOPPENDING))
        return false;
    Assert(proc->remaining, "pending stop requires a remaining thread\n");
    task_clear_flag(task, TF_STOPPENDING);
    return --proc->remaining == 0;
}

int proc_add_thread(struct task *task)
{
    struct proc *proc = task->proc;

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
    pid_publish(task);
    recalc_sigpending(task);
    spin_unlock(&proc->lock);
    return 0;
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
