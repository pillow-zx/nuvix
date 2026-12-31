#ifndef _NUVIX_PGRP_H
#define _NUVIX_PGRP_H

#include <nuvix/proc.h>

struct session {
    struct pid *sid;
    struct list_head groups;
};

struct pgrp {
    struct pid *pgid;
    struct session *session;
    struct list_head sibling;
    struct list_head members;
};

static inline struct session *proc_session(const struct proc *proc)
{
    return proc->pgrp->session;
}

static inline bool proc_is_session_leader(const struct proc *proc)
{
    return proc->pid == proc_session(proc)->sid;
}

static inline bool proc_is_pgrp_leader(const struct proc *proc)
{
    return proc->pid == proc->pgrp->pgid;
}

#endif
