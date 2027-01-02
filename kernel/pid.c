#include <nuvix/pid.h>
#include <nuvix/proc.h>
#include <nuvix/procfs.h>
#include <nuvix/bitmap.h>
#include <nuvix/errno.h>
#include <nuvix/hashtable.h>
#include "internal.h"

static struct {
    DECLARE_BITMAP(map, PID_MAX);
    DECLARE_HASHTABLE(table, 8);
    unsigned int next;
    IFDEF(CONFIG_PROC_FS, uint64_t procs_created);
} pidmanager = {
    .map = {BIT_MASK(0)},
    .next = PID_INIT,
};

struct pid *pid_alloc(void)
{
    struct pid *pid __free(kfree) =
        kmalloc(sizeof(*pid), ALLOC_WAIT | ALLOC_ZERO);
    unsigned long nr;

    if (!pid)
        return ERR_PTR(-ENOMEM);
    spin_lock(&proctree_lock);
    nr = find_next_zero_bit(pidmanager.map, PID_MAX, pidmanager.next);
    if (nr == PID_MAX) {
        nr = find_next_zero_bit(pidmanager.map, pidmanager.next, PID_INIT);
        if (nr == pidmanager.next) {
            spin_unlock(&proctree_lock);
            return ERR_PTR(-EAGAIN);
        }
    }
    set_bit(nr, pidmanager.map);
    pidmanager.next = nr + 1;
    if (pidmanager.next == PID_MAX)
        pidmanager.next = PID_INIT;
    spin_unlock(&proctree_lock);
    refcount_set(&pid->refcount, 1);
    pid->nr = nr;
    return move(pid);
}

struct pid *pid_find_locked(pid_t nr)
{
    struct pid *pid;

    assert_spin_locked(&proctree_lock);
    hash_for_each_possible (pidmanager.table, pid, hash_node, nr) {
        if (pid->nr == nr)
            return pid;
    }
    return NULL;
}

struct pid *pid_next_proc_locked(pid_t start)
{
    unsigned long nr;

    assert_spin_locked(&proctree_lock);
    for (nr = find_next_bit(pidmanager.map, PID_MAX, start); nr < PID_MAX;
         nr = find_next_bit(pidmanager.map, PID_MAX, nr + 1)) {
        struct pid *pid = pid_find_locked(nr);

        if (pid && pid->proc)
            return pid;
    }
    return NULL;
}

void pid_discard(struct pid *pid)
{
    if (!pid)
        return;
    spin_lock(&proctree_lock);
    clear_bit(pid->nr, pidmanager.map);
    spin_unlock(&proctree_lock);
    pid_put(pid);
}

void pid_publish_locked(struct pid *pid)
{
    assert_spin_locked(&proctree_lock);
    Assert(hlist_unhashed(&pid->hash_node),
           "task identity already published\n");
    hash_add(pidmanager.table, &pid->hash_node, pid->nr);
#ifdef CONFIG_PROC_FS
    if (pid->proc)
        ++pidmanager.procs_created;
#endif
}

void pid_release_locked(struct pid *pid)
{
    assert_spin_locked(&proctree_lock);
    if (pid->task || pid->proc || pid->pgrp || pid->session)
        return;
    hash_del(&pid->hash_node);
    clear_bit(pid->nr, pidmanager.map);
    pid_put(pid);
}

#ifdef CONFIG_PROC_FS
uint64_t pid_procs_created(void)
{
    uint64_t total;

    spin_lock(&proctree_lock);
    total = pidmanager.procs_created;
    spin_unlock(&proctree_lock);
    return total;
}
#endif

#ifdef CONFIG_PROC_FS
static int pid_max_show(struct procfs_buf *buf, void *data)
{
    (void)data;
    procfs_printf(buf, "%d\n", PID_MAX);
    return 0;
}

PROCFS_FILE("sys/kernel/pid_max", 0444, pid_max_show);
#endif
