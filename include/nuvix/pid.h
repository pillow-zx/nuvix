#ifndef _NUVIX_PID_H
#define _NUVIX_PID_H

#include <nuvix/cleanup.h>
#include <nuvix/hlist.h>
#include <nuvix/refcount.h>
#include <nuvix/alloc.h>

#define PID_INIT 1
#define PID_MAX  32768

struct pid {
    refcount_t refcount;
    pid_t nr;
    struct hlist_node hash_node;
    struct task *task;
    struct proc *proc;
    struct pgrp *pgrp;
    struct session *session;
};

static inline struct pid *pid_get(struct pid *pid)
{
    if (pid)
        refcount_inc(&pid->refcount);
    return pid;
}

static inline void pid_put(struct pid *pid)
{
    if (!pid || !refcount_dec_and_test(&pid->refcount))
        return;
    Assert(hlist_unhashed(&pid->hash_node), "cannot free a reserved ID\n");
    kfree(pid);
}

DECLARE_FREE(pid_put, struct pid *, if (_T) pid_put(_T))

struct pid *pid_find_locked(pid_t nr);
struct pid *pid_next_proc_locked(pid_t start);

#endif /* _NUVIX_PID_H */
