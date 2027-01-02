#include <nuvix/task.h>
#include <nuvix/fdtable.h>
#include <nuvix/mm.h>
#include <nuvix/page.h>
#include <nuvix/alloc.h>
#include <nuvix/pid.h>
#include <nuvix/pgrp.h>
#include <nuvix/tty.h>
#include <nuvix/proc.h>
#include <nuvix/layout.h>
#include <nuvix/assert.h>
#include <nuvix/preempt.h>
#include <nuvix/sched.h>
#include <nuvix/vfs.h>
#include <nuvix/syscall.h>
#include <nuvix/wait.h>
#include <nuvix/uaccess.h>
#include <nuvix/string.h>
#include <nuvix/path.h>
#include <nuvix/completion.h>
#include <nuvix/futex.h>
#include <nuvix/resource.h>
#include <nuvix/vmstat.h>
#include <asm/trap.h>
#include "internal.h"

static_assert(KSTACK_ORDER < CONFIG_MAX_ORDER,
              "kernel task stack order must be smaller than MAX_ORDER");

atomic_t nr_threads = ATOMIC_INIT(0);

static DEFINE_WAIT_QUEUE(child_wait);

#define WNOHANG    1
#define WUNTRACED  2
#define WSTOPPED   WUNTRACED
#define WEXITED    4
#define WCONTINUED 8
#define WNOWAIT    0x01000000

#define P_ALL      0
#define P_PID      1
#define P_PGID     2

extern char boot_stack[];

struct task boot_task = {
    .refcount = REFCOUNT_INIT(1),
    .cpu_id = 0,
    .state = TASK_NEW,
    .thread = LIST_INIT_HEAD(boot_task.thread),
    .preempt_count = INIT_PREEMPT_COUNT,
    .flags = ATOMIC_INIT(0),
    .kstack = boot_stack,
};

void *kstack_alloc(unsigned long flags)
{
    struct page *page = alloc_pages(KSTACK_ORDER, flags);

    if (!page)
        return NULL;
    vmstat_add(VMSTAT_KSTACK, 1L << KSTACK_ORDER);
    return page_to_virt(page);
}

static void kstack_free(void *stack)
{
    vmstat_add(VMSTAT_KSTACK, -(1L << KSTACK_ORDER));
    free_pages(phys_to_page(__pa((vaddr_t)stack)));
}

static struct task *task_new(unsigned long flags)
{
    struct task *task __free(kfree) = NULL;

    task = kmalloc(sizeof(*task), flags | ALLOC_ZERO);
    if (!task)
        return NULL;

    task->kstack = kstack_alloc(flags);
    if (!task->kstack)
        return NULL;

    refcount_set(&task->refcount, 1);
    task->cpu_id = TASK_CPU_NONE;
    task->state = TASK_NEW;
    spin_lock_init(&task->lock);
    INIT_LIST_HEAD(&task->thread);
    task->preempt_count = INIT_PREEMPT_COUNT;
    task->ctx.sp = (vaddr_t)task->kstack + KSTACK_SIZE;
    return move(task);
}

struct task *ktask_alloc(int (*fn)(void *), void *arg)
{
    struct task *task = task_new(ALLOC_NOWAIT);

    if (task)
        arch_ktask_init(&task->ctx, fn, arg);
    return task;
}

struct task *task_alloc(void)
{
    struct task *task = task_new(ALLOC_WAIT);

    if (task) {
        signal_task_init(task);
        task_set_flag(task, TF_FORKNOEXEC);
    }
    return task;
}

int task_prepare_tid(struct task *task)
{
    struct pid *pid = pid_alloc();

    if (IS_ERR(pid))
        return PTR_ERR(pid);
    task->tid = pid;
    return 0;
}

pid_t task_tid(const struct task *task)
{
    pid_t nr;

    spin_lock(&proctree_lock);
    nr = task->tid ? task->tid->nr : 0;
    spin_unlock(&proctree_lock);
    return nr;
}

DEFINE_SYSCALL(gettid)
{
    return task_tid(current);
}

struct task *task_find(pid_t tid)
{
    struct pid *pid;
    struct task *task;

    spin_lock(&proctree_lock);
    pid = pid_find_locked(tid);
    task = pid ? pid->task : NULL;
    if (task)
        task_get(task);
    spin_unlock(&proctree_lock);
    return task;
}

static void task_unpublish(struct task *task)
{
    struct proc *proc = task->proc;
    struct pid *pid;

    spin_lock(&proctree_lock);
    pid = move(task->tid);
    Assert(pid && pid->task == task, "ID removal requires a published task\n");
    if (task == proc->leader) {
        pgrp_leave_locked(proc);
        proc->leader = NULL;
        proc->pid = NULL;
        pid->proc = NULL;
    }
    atomic_dec(&nr_threads);
    pid->task = NULL;
    pid_release_locked(pid);
    spin_unlock(&proctree_lock);
}

void task_get(struct task *task)
{
    refcount_inc(&task->refcount);
}

static void free_resource(struct task *task)
{
    struct fdtable *fdt;
    struct fs_struct *fs;
    struct mm_struct *mm;

    spin_lock(&task->lock);
    fdt = task->fdtable;
    fs = task->fs;
    task->fdtable = NULL;
    task->fs = NULL;
    spin_unlock(&task->lock);

    mm = task->mm;
    task->mm = NULL;

    fdtable_put(fdt);
    fs_put(fs);
    mm_put(mm);
}

void task_free(struct task *task)
{
    if (WARN(task->state != TASK_NEW, "cannot discard a published task\n"))
        return;
    pid_discard(move(task->tid));
    if (task->proc)
        free_resource(task);
    kstack_free(task->kstack);
    task->kstack = NULL;
    task_put(task);
}

static bool proc_waitable(struct proc *proc)
{
    bool empty;

    assert_spin_locked(&child_wait.lock);
    spin_lock(&proc->lock);
    empty = list_empty(&proc->threads);
    spin_unlock(&proc->lock);

    return !proc->leader->kstack && proc->leader->state == TASK_ZOMBIE && empty;
}

static bool wait_stopped(struct proc *proc, int *status)
{
    int sig = 0;

    assert_spin_locked(&child_wait.lock);
    spin_lock(&proc->lock);
    if (atomic_read(&proc->state) == PROC_STOPPING && !proc->remaining) {
        sig = proc->sigstop;
        proc->sigstop = 0;
    }
    spin_unlock(&proc->lock);
    if (!sig)
        return false;
    *status = (sig << 8) | 0x7f;
    return true;
}

void wake_child_waiters(void)
{
    wake_up_all(&child_wait);
}

static void notify_parent(struct proc *proc)
{
    siginfo_t info = {0};
    int status = proc->status;

    info.si_signo = SIGCHLD;
    info.si_pid = proc_pid(proc);
    info.si_code = (status & 0x7f) ? CLD_KILLED : CLD_EXITED;
    info.si_status = (status & 0x7f) ? status & 0x7f : status >> 8;
    send_signal(proc->parent, NULL, &info);
    wake_up_all_locked(&child_wait);
}

static void reparent_children(struct proc *proc)
{
    struct proc *child, *next;
    struct proc *reaper = init;

    assert_spin_locked(&child_wait.lock);
    list_for_each_entry_safe (child, next, &proc->children, sibling) {
        proc_reparent(child, reaper);
        if (proc_waitable(child))
            notify_parent(child);
    }
}

void task_vfork_done(struct task *task)
{
    spin_lock(&task->lock);
    struct completion *done = move(task->done);

    if (done)
        complete(done);
    spin_unlock(&task->lock);
}

static void task_mm_release(void)
{
    uint32_t *addr;

    IFDEF(CONFIG_FUTEX, futex_release());
    addr = move(current->clear_child_tid);
    if (addr && refcount_read(&current->mm->urefs) > 1) {
        uint32_t zero = 0;
        size_t nocopied = copy_to_user(addr, &zero, sizeof(zero));
        (void)nocopied;
        IFDEF(CONFIG_FUTEX, (void)futex_wake(addr, 1));
    }
}

__noreturn void task_exit(int status)
{
    struct task *task = current;

    might_sleep();
    task->exit = status;
    if (task->proc) {
        struct proc *proc = task->proc;
        struct task *thread;
        bool stopped, last = true;

        spin_lock(&proc->lock);
        task_set_flag(task, TF_EXITING);
        stopped = proc_finish_stop_locked(task);
        recalc_sigpending(task);
        for_each_thread (proc, thread) {
            if (!task_test_flag(thread, TF_EXITING)) {
                last = false;
                break;
            }
        }
        spin_unlock(&proc->lock);
        if (last)
            proc_itreal_stop(proc);
        if (stopped)
            wake_child_waiters();
        task_mm_release();
        free_resource(task);
        task_vfork_done(task);
    }
    preempt_disable();
    sched_exit();
}

static void start_group_exit(struct proc *proc, int status)
{
    struct task *task;

    assert_spin_locked(&proc->lock);
    if (atomic_read(&proc->state) == PROC_EXITING)
        return;
    proc->status = status;
    proc->sigstop = 0;
    proc->remaining = 0;
    atomic_set_release(&proc->state, PROC_EXITING);
    for_each_thread (proc, task) {
        task_clear_flag(task, TF_STOPPENDING);
        if (task != current)
            sched_wake_group_exit(task);
    }
}

void proc_kill(struct proc *proc)
{
    spin_lock(&proc->lock);
    if (!list_empty(&proc->threads))
        start_group_exit(proc, SIGKILL);
    spin_unlock(&proc->lock);
}

__noreturn void task_exit_group(int status)
{
    struct proc *proc = current->proc;

    spin_lock(&proc->lock);
    if (atomic_read(&proc->state) == PROC_EXITING)
        status = proc->status;
    else if (proc->done)
        status = 0;
    else
        start_group_exit(proc, status);
    spin_unlock(&proc->lock);
    task_exit(status);
}

static int de_thread(struct proc *proc)
{
    struct task *thread;
    DEFINE_COMPLETION(done);
    int ret = 0;

    spin_lock(&proc->lock);
    if (proc->done || fatal_signal_pending(current)) {
        spin_unlock(&proc->lock);
        return -EAGAIN;
    }
    proc->done = &done;
    if (!list_is_singular(&proc->threads)) {
        for_each_thread (proc, thread) {
            if (thread != current && !task_test_flag(thread, TF_EXITING))
                signal_kill(thread);
        }
        spin_unlock(&proc->lock);
        ret = wait_for_completion_killable(&done);
        spin_lock(&proc->lock);
    }
    if (fatal_signal_pending(current))
        ret = -EAGAIN;
    proc->done = NULL;
    spin_unlock(&proc->lock);
    return ret;
}

int exec_mm_release(void)
{
    struct proc *proc = current->proc;
    struct task *old;
    unsigned long flags;
    int ret = de_thread(proc);

    if (ret)
        return ret;
    task_mm_release();
    if (proc->leader == current)
        return 0;

    spin_lock_irqsave(&child_wait.lock, flags);
    spin_lock(&proc->lock);
    old = proc_replace_leader(current);
    atomic_dec(&nr_threads);
    spin_unlock(&proc->lock);
    spin_unlock_irqrestore(&child_wait.lock, flags);
    task_put(old);
    return 0;
}

void task_finish_exit(struct task *task)
{
    kstack_free(task->kstack);
    if (task->proc) {
        unsigned long flags;
        bool leader;

        spin_lock_irqsave(&child_wait.lock, flags);
        task->kstack = NULL;
        leader = task == task->proc->leader;

        if (!leader)
            task_unpublish(task);
        if (proc_remove_thread(task)) {
            Assert(task->proc != init, "init cannot exit\n");
            tty_proc_exit(task->proc);
            reparent_children(task->proc);
            notify_parent(task->proc);
        }
        spin_unlock_irqrestore(&child_wait.lock, flags);
        if (!leader)
            task_put(task);
    } else {
        atomic_dec(&nr_threads);
        task->kstack = NULL;
    }
    task_put(task);
}

void task_put(struct task *task)
{
    if (!refcount_dec_and_test(&task->refcount))
        return;
    if (task->proc)
        signal_task_free(task);
    proc_put(task->proc);
    kfree(task);
}

DEFINE_SYSCALL(exit, int, code)
{
    task_exit((code & 0xff) << 8);
}

DEFINE_SYSCALL(exit_group, int, code)
{
    task_exit_group((code & 0xff) << 8);
}

DEFINE_SYSCALL(set_tid_address, uint32_t *, tidptr)
{
    current->clear_child_tid = tidptr;
    return task_tid(current);
}

static int copy_proc(struct task *child, unsigned long uflags)
{
    if (uflags & CLONE_THREAD) {
        proc_get(current->proc);
        child->proc = current->proc;
    } else {
        child->proc = proc_alloc(child);
        if (!child->proc)
            return -ENOMEM;
        spin_lock(&current->proc->lock);
        memcpy(child->proc->rlim, current->proc->rlim,
               sizeof(child->proc->rlim));
        spin_unlock(&current->proc->lock);
    }
    return 0;
}

static int copy_mm(struct task *child, unsigned long uflags)
{
    if (uflags & CLONE_VM) {
        mm_get(current->mm);
        child->mm = current->mm;
        return 0;
    }
    child->mm = mm_alloc();
    if (!child->mm)
        return -ENOMEM;
    return mm_clone(child->mm, current->mm);
}

static int copy_files(struct task *child, unsigned long uflags)
{
    if (uflags & CLONE_FILES) {
        fdtable_get(current->fdtable);
        child->fdtable = current->fdtable;
    } else {
        child->fdtable = fdtable_clone(current->fdtable);
        if (!child->fdtable)
            return -ENOMEM;
    }
    if (uflags & CLONE_FS) {
        fs_get(current->fs);
        child->fs = current->fs;
    } else {
        child->fs = fs_clone(current->fs);
        if (!child->fs)
            return -ENOMEM;
    }
    return 0;
}

static int copy_signals(struct task *child, unsigned long uflags)
{
    if (uflags & CLONE_SIGHAND) {
        sighand_get(current->sighand);
        child->sighand = current->sighand;
    } else {
        child->sighand = sighand_clone(current->sighand);
        if (!child->sighand)
            return -ENOMEM;
    }
    spin_lock(&current->proc->lock);
    child->blocked = current->blocked;
    if (!(uflags & CLONE_VM) || (uflags & CLONE_VFORK))
        child->sigstack = current->sigstack;
    spin_unlock(&current->proc->lock);
    return 0;
}

static int copy_task(struct task *child, unsigned long flags)
{
    int ret = copy_proc(child, flags);

    if (ret)
        return ret;
    ret = copy_mm(child, flags);
    if (ret)
        return ret;
    ret = copy_files(child, flags);
    if (ret)
        return ret;
    spin_lock(&current->lock);
    memcpy(child->name, current->name, sizeof(child->name));
    spin_unlock(&current->lock);
    ret = copy_signals(child, flags);
    if (ret)
        return ret;
    return task_prepare_tid(child);
}

static int publish_child(struct task *child)
{
    unsigned long flags;
    int ret;

    spin_lock_irqsave(&child_wait.lock, flags);
    if (child->proc != current->proc)
        proc_reparent(child->proc, current->proc);
    ret = proc_add_thread(child);
    if (ret && child->proc != current->proc)
        proc_reparent(child->proc, NULL);
    spin_unlock_irqrestore(&child_wait.lock, flags);
    if (!ret)
        sched_publish(child);
    return ret;
}

DEFINE_SYSCALL(clone, unsigned long, uflags, unsigned long, newsp,
               pid_t *, parent_tid, unsigned long, tls, uint32_t *, child_tid)
{
    struct task *child __free(task) = NULL;
    struct task *vfork_child __free(task_put) = NULL;
    DEFINE_COMPLETION(done);
    pid_t pid;
    int ret;

    (void)newsp;
    (void)tls;
    if ((uflags & CLONE_SIGHAND) && !(uflags & CLONE_VM))
        return -EINVAL;
    if ((uflags & CLONE_THREAD) && !(uflags & CLONE_SIGHAND))
        return -EINVAL;
    child = task_alloc();
    if (!child)
        return -ENOMEM;
    ret = copy_task(child, uflags);
    if (ret)
        return ret;
    arch_task_clone(child);
    pid = task_tid(child);
    if (uflags & CLONE_PARENT_SETTID) {
        size_t nocopied = copy_to_user(parent_tid, &pid, sizeof(pid));
        (void)nocopied;
    }
    if (uflags & CLONE_CHILD_CLEARTID)
        child->clear_child_tid = child_tid;
    if (uflags & CLONE_VFORK) {
        child->done = &done;
        task_get(child);
        vfork_child = child;
    }
    ret = publish_child(child);
    if (ret)
        return ret;
    keep(child);
    if (vfork_child) {
        (void)wait_for_completion_killable(&done);
        spin_lock(&vfork_child->lock);
        vfork_child->done = NULL;
        spin_unlock(&vfork_child->lock);
    }
    return pid;
}

struct wait_event {
    pid_t pid;
    int status;
    uint64_t utime;
    uint64_t stime;
};

static void rusage_from_ticks(struct rusage *ru, uint64_t utime, uint64_t stime)
{
    memset(ru, 0, sizeof(*ru));
    time_timeval_from_ticks(utime, &ru->ru_utime);
    time_timeval_from_ticks(stime, &ru->ru_stime);
}

enum wait_mode {
    WAIT_ALL,
    WAIT_PID,
    WAIT_PGID,
};

static bool wait_matches(enum wait_mode mode, pid_t id, const struct proc *child)
{
    if (mode == WAIT_PID)
        return proc_pid(child) == id;
    if (mode == WAIT_PGID)
        return proc_pgid(child) == id;
    return true;
}

static long wait_child(enum wait_mode mode, pid_t id, int options,
                       struct wait_event *event)
{
    struct proc *child;
    struct task *dead = NULL;
    struct wait_entry wait;
    unsigned long flags;
    long ret;

    wait_entry_init(&wait);
    for (;;) {
        preempt_disable();
        spin_lock_irqsave(&child_wait.lock, flags);
        finish_wait_locked(&child_wait, &wait);
        ret = -ECHILD;
        list_for_each_entry (child, &current->proc->children, sibling) {
            struct task *leader = child->leader;
            bool exited;

            if (!wait_matches(mode, id, child))
                continue;
            ret = 0;
            exited = proc_waitable(child);
            if (exited) {
                event->status = child->status;
                event->utime = child->utime + child->cutime;
                event->stime = child->stime + child->cstime;
            } else if (!(options & WUNTRACED) ||
                       !wait_stopped(child, &event->status))
                continue;
            event->pid = proc_pid(child);
            ret = event->pid;
            if (exited && !(options & WNOWAIT)) {
                dead = leader;
                spin_lock(&child->lock);
                task_unpublish(leader);
                spin_unlock(&child->lock);
                proc_reparent(child, NULL);
            }
            break;
        }
        if (ret || (options & WNOHANG))
            break;
        if (signal_pending(current)) {
            ret = -ERESTARTSYS;
            break;
        }
        prepare_to_wait_locked(&child_wait, &wait, TASK_INTERRUPTIBLE);
        spin_unlock_irqrestore(&child_wait.lock, flags);
        sched_park();
    }
    spin_unlock_irqrestore(&child_wait.lock, flags);
    preempt_enable();
    if (dead) {
        spin_lock(&current->proc->lock);
        current->proc->cutime += event->utime;
        current->proc->cstime += event->stime;
        spin_unlock(&current->proc->lock);
        task_put(dead);
    }
    return ret;
}

DEFINE_SYSCALL(wait4, pid_t, pid, int *, status, int, options,
               struct rusage *, urusage)
{
    struct wait_event event = {0};
    long ret;

    if ((pid != -1 && pid <= 0) || (options & ~(WNOHANG | WUNTRACED)))
        return -EINVAL;

    ret = wait_child(pid == -1 ? WAIT_ALL : WAIT_PID, pid, options, &event);
    if (ret <= 0)
        return ret;
    if (status && copy_to_user(status, &event.status, sizeof(event.status)))
        return -EFAULT;
    if (urusage) {
        struct rusage ru;

        rusage_from_ticks(&ru, event.utime, event.stime);
        if (copy_to_user(urusage, &ru, sizeof(ru)))
            return -EFAULT;
    }
    return ret;
}

DEFINE_SYSCALL(waitid, int, which, pid_t, id, siginfo_t *, infop, int, options,
               struct rusage *, urusage)
{
    enum wait_mode mode;
    struct wait_event event = {0};
    siginfo_t info = {0};
    long ret;

    if (options & ~(WNOHANG | WSTOPPED | WEXITED | WCONTINUED | WNOWAIT))
        return -EINVAL;
    if (options & (WSTOPPED | WCONTINUED))
        return -ENOTSUPP;
    if (!(options & WEXITED))
        return -EINVAL;
    switch (which) {
    case P_PID:
        mode = WAIT_PID;
        break;
    case P_PGID:
        mode = WAIT_PGID;
        break;
    case P_ALL:
        mode = WAIT_ALL;
        break;
    default:
        return -EINVAL;
    }
    if (mode == WAIT_PID && id <= 0)
        return -EINVAL;
    if (mode == WAIT_PGID && id < 0)
        return -EINVAL;
    if (mode == WAIT_PGID && !id)
        id = proc_pgid(current->proc);

    ret = wait_child(mode, id, options, &event);
    if (ret < 0)
        return ret;
    if (ret > 0) {
        info.si_signo = SIGCHLD;
        info.si_pid = event.pid;
        info.si_code = (event.status & 0x7f) ? CLD_KILLED : CLD_EXITED;
        info.si_status =
            (event.status & 0x7f) ? event.status & 0x7f : event.status >> 8;
    }
    if (infop && copy_to_user(infop, &info, sizeof(info)))
        return -EFAULT;
    if (ret > 0 && urusage) {
        struct rusage ru;

        rusage_from_ticks(&ru, event.utime, event.stime);
        if (copy_to_user(urusage, &ru, sizeof(ru)))
            return -EFAULT;
    }
    return ret > 0 ? 0 : ret;
}

DEFINE_SYSCALL(getrusage, int, who, struct rusage *, urusage)
{
    struct proc *proc = current->proc;
    struct rusage ru;
    uint64_t utime = 0, stime = 0;

    switch (who) {
    case RUSAGE_SELF: {
        struct task *t;

        task_acct_flush();
        spin_lock(&proc->lock);
        utime = proc->utime;
        stime = proc->stime;
        for_each_thread (proc, t) {
            utime += READ_ONCE(t->utime);
            stime += READ_ONCE(t->stime);
        }
        spin_unlock(&proc->lock);
        break;
    }
    case RUSAGE_CHILDREN:
        spin_lock(&proc->lock);
        utime = proc->cutime;
        stime = proc->cstime;
        spin_unlock(&proc->lock);
        break;
    case RUSAGE_THREAD:
        task_acct_flush();
        utime = READ_ONCE(current->utime);
        stime = READ_ONCE(current->stime);
        break;
    default:
        return -EINVAL;
    }

    rusage_from_ticks(&ru, utime, stime);
    if (copy_to_user(urusage, &ru, sizeof(ru)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(prlimit64, pid_t, pid, unsigned int, resource,
               const struct rlimit64 *, unew, struct rlimit64 *, uold)
{
    struct rlimit64 new_rlim, old_rlim;
    struct task *target __free(task_put) = NULL;
    struct proc *proc;

    if (pid < 0 || resource >= RLIM_NLIMITS)
        return -EINVAL;
    if (unew) {
        if (copy_from_user(&new_rlim, unew, sizeof(new_rlim)))
            return -EFAULT;
        if (new_rlim.rlim_cur > new_rlim.rlim_max)
            return -EINVAL;
        if (resource == RLIMIT_NOFILE && new_rlim.rlim_max > NR_OPEN_MAX)
            return -EPERM;
    }

    if (pid) {
        target = task_find(pid);
        if (!target || !target->proc)
            return -ESRCH;
        proc = target->proc;
    } else {
        proc = current->proc;
    }

    spin_lock(&proc->lock);
    old_rlim = proc->rlim[resource];
    if (unew) {
        WRITE_ONCE(proc->rlim[resource].rlim_cur, new_rlim.rlim_cur);
        WRITE_ONCE(proc->rlim[resource].rlim_max, new_rlim.rlim_max);
    }
    spin_unlock(&proc->lock);

    if (uold && copy_to_user(uold, &old_rlim, sizeof(old_rlim)))
        return -EFAULT;
    return 0;
}
