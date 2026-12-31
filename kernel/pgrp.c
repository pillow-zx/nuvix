#include <nuvix/pgrp.h>
#include <nuvix/task.h>
#include <nuvix/errno.h>
#include <nuvix/syscall.h>
#include <asm/trap.h>
#include "internal.h"

void pgrp_leave_locked(struct proc *proc)
{
    struct pgrp *group;
    struct session *session;

    assert_spin_locked(&proctree_lock);
    group = move(proc->pgrp);
    list_del(&proc->node);
    if (!list_empty(&group->members))
        return;

    session = group->session;
    list_del(&group->sibling);
    group->pgid->pgrp = NULL;
    pid_release_locked(group->pgid);
    kfree(group);

    if (!list_empty(&session->groups))
        return;
    session->sid->session = NULL;
    pid_release_locked(session->sid);
    kfree(session);
}

static void pgrp_join_locked(struct proc *proc, struct pgrp *group)
{
    assert_spin_locked(&proctree_lock);
    if (proc->pgrp == group)
        return;
    if (proc->pgrp)
        pgrp_leave_locked(proc);
    proc->pgrp = group;
    list_add(&proc->node, &group->members);
}

static int pgrp_create_locked(struct proc *proc, struct session *session)
{
    struct pgrp *group;

    assert_spin_locked(&proctree_lock);
    group = kmalloc(sizeof(*group), ALLOC_NOWAIT);
    if (!group)
        return -ENOMEM;
    group->pgid = proc->pid;
    group->session = session;
    INIT_LIST_HEAD(&group->members);
    list_add(&group->sibling, &session->groups);
    group->pgid->pgrp = group;
    pgrp_join_locked(proc, group);
    return 0;
}

static int session_create_locked(struct proc *proc)
{
    struct session *session;
    int ret;

    assert_spin_locked(&proctree_lock);
    session = kmalloc(sizeof(*session), ALLOC_NOWAIT);
    if (!session)
        return -ENOMEM;
    session->sid = proc->pid;
    INIT_LIST_HEAD(&session->groups);
    ret = pgrp_create_locked(proc, session);
    if (ret) {
        kfree(session);
        return ret;
    }
    session->sid->session = session;
    proc->tty = NULL;
    return 0;
}

int pgrp_inherit_locked(struct proc *proc)
{
    assert_spin_locked(&proctree_lock);
    if (!proc->parent)
        return session_create_locked(proc);
    pgrp_join_locked(proc, proc->parent->pgrp);
    proc->tty = proc->parent->tty;
    return 0;
}

DEFINE_SYSCALL(setpgid, pid_t, nr, pid_t, pgid)
{
    struct pid *pid;
    struct proc *proc;
    int ret;

    spin_lock(&proctree_lock);
    if (!nr)
        nr = current->proc->pid->nr;
    if (!pgid)
        pgid = nr;
    ret = -EINVAL;
    if (pgid < 0)
        goto out;
    ret = -ESRCH;
    pid = pid_find_locked(nr);
    if (!pid || !pid->task)
        goto out;
    ret = -EINVAL;
    proc = pid->proc;
    if (!proc)
        goto out;
    if (proc != current->proc) {
        ret = -ESRCH;
        if (proc->parent != current->proc)
            goto out;
        ret = -EPERM;
        if (proc_session(proc) != proc_session(current->proc))
            goto out;
        ret = -EACCES;
        if (!task_test_flag(proc->leader, TF_FORKNOEXEC))
            goto out;
    }

    ret = -EPERM;
    if (proc_is_session_leader(proc))
        goto out;
    if (pgid == nr && !pid->pgrp) {
        ret = pgrp_create_locked(proc, proc_session(proc));
        goto out;
    }
    pid = pid_find_locked(pgid);
    if (!pid || !pid->pgrp || pid->pgrp->session != proc_session(proc))
        goto out;
    pgrp_join_locked(proc, pid->pgrp);
    ret = 0;
out:
    spin_unlock(&proctree_lock);
    return ret;
}

DEFINE_SYSCALL(setsid)
{
    struct proc *proc = current->proc;
    int ret = -EPERM;

    spin_lock(&proctree_lock);
    if (proc_is_session_leader(proc) || proc->pid->pgrp)
        goto out;
    ret = session_create_locked(proc);
    if (!ret)
        ret = proc->pid->nr;
out:
    spin_unlock(&proctree_lock);
    return ret;
}

pid_t proc_pgid(const struct proc *proc)
{
    pid_t nr;

    spin_lock(&proctree_lock);
    nr = proc->pgrp ? proc->pgrp->pgid->nr : 0;
    spin_unlock(&proctree_lock);
    return nr;
}

static pid_t proc_sid(const struct proc *proc)
{
    pid_t nr;

    spin_lock(&proctree_lock);
    nr = proc->pgrp ? proc_session(proc)->sid->nr : 0;
    spin_unlock(&proctree_lock);
    return nr;
}

static struct proc *find_task_proc_locked(pid_t tid)
{
    struct pid *pid = pid_find_locked(tid);

    return pid && pid->task ? pid->task->proc : NULL;
}

DEFINE_SYSCALL(getpgid, pid_t, nr)
{
    struct proc *proc;
    pid_t pgid;

    if (!nr)
        return proc_pgid(current->proc);
    spin_lock(&proctree_lock);
    proc = find_task_proc_locked(nr);
    pgid = proc ? proc->pgrp->pgid->nr : -ESRCH;
    spin_unlock(&proctree_lock);
    return pgid;
}

DEFINE_SYSCALL(getsid, pid_t, nr)
{
    struct proc *proc;
    pid_t sid;

    if (!nr)
        return proc_sid(current->proc);
    spin_lock(&proctree_lock);
    proc = find_task_proc_locked(nr);
    sid = proc ? proc_session(proc)->sid->nr : -ESRCH;
    spin_unlock(&proctree_lock);
    return sid;
}
