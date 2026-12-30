#ifndef _NUVIX_PID_H
#define _NUVIX_PID_H

#include <nuvix/cleanup.h>
#include <nuvix/hlist.h>
#include <nuvix/refcount.h>
#include <nuvix/alloc.h>

typedef int pid_t;

#define PID_INIT 1
#define PID_MAX  32768

enum pid_type {
    PIDTYPE_TID,
    PIDTYPE_TGID,
    PIDTYPE_PGID,
    PIDTYPE_SID,
    PIDTYPE_MAX,
};

struct pid {
    refcount_t refcount;
    pid_t nr;
    unsigned int nr_users;
    struct hlist_node hash_node;
    struct hlist_head tasks[PIDTYPE_MAX];
};

struct task;
struct proc;
struct siginfo;
struct tty;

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
    Assert(!pid->nr_users && hlist_unhashed(&pid->hash_node),
           "cannot free a reserved ID\n");
    kfree(pid);
}

pid_t task_pid_nr(const struct task *task, enum pid_type type);

int pid_prepare(struct task *task, struct task *parent);

void pid_discard(struct task *task);

void pid_publish(struct task *task);

void pid_unpublish(struct task *task);

void pid_take_leader(struct task *task, struct task *old);

void pid_reparent(struct proc *proc, struct proc *parent);

int pid_setsid(struct task *task);

DECLARE_FREE(pid_put, struct pid *, if (_T) pid_put(_T))

struct task *pid_lookup_task(pid_t nr, enum pid_type type);

struct task *pid_get_task(struct pid *pid, enum pid_type type);

struct tty *pid_get_ctty(void);

int pid_set_ctty(struct tty *tty);

void pid_exit_tty(struct proc *proc);

struct pid *pid_tty_pgrp(struct tty *tty);

pid_t pid_tcgetpgrp(struct tty *tty);

int pid_tcsetpgrp(struct tty *tty, pid_t pgid);

int broadcast_signal(const struct siginfo *info);

int send_group_signal(pid_t pgid, const struct siginfo *info);

int send_group_signal_pid(struct pid *pgrp, const struct siginfo *info);

pid_t task_ppid_nr(const struct task *task);

#ifdef CONFIG_PROC_FS
uint64_t pid_procs_created(void);
pid_t pid_next_proc(pid_t start);
#endif

#endif /* _NUVIX_PID_H */
