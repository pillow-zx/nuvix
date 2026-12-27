#include <nuvix/poll.h>
#include <nuvix/alloc.h>
#include <nuvix/bitops.h>
#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/fdtable.h>
#include <nuvix/fs.h>
#include <nuvix/list.h>
#include <nuvix/macro.h>
#include <nuvix/preempt.h>
#include <nuvix/sched.h>
#include <nuvix/signal.h>
#include <nuvix/spinlock.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/time.h>
#include <nuvix/timer.h>
#include <nuvix/uaccess.h>
#include <nuvix/wait.h>
#include <asm/trap.h>

#define POLL_IN  (POLLIN | POLLERR | POLLHUP)
#define POLL_OUT (POLLOUT | POLLERR)
#define POLL_EX  POLLPRI

struct poll_waiter {
    struct wait_entry wait;
    struct wait_queue *queue;
    struct list_head node;
};

struct poll_sleep {
    struct list_head waiters;
    uint64_t deadline;
    struct timer timer;
    struct task *task;
    int err;
};

static void poll_timeout(struct timer *timer)
{
    struct poll_sleep *sleep = container_of(timer, struct poll_sleep, timer);

    sched_wake(sleep->task);
}

void poll_add(struct wait_queue *queue, struct poll_table *table)
{
    struct poll_sleep *sleep;
    struct poll_waiter *w;

    assert_spin_locked(&queue->lock);
    if (!table || table->sleep->err)
        return;

    sleep = table->sleep;
    list_for_each_entry (w, &sleep->waiters, node) {
        if (w->queue == queue)
            return;
    }

    w = kmalloc(sizeof(*w), ALLOC_NOWAIT);
    if (!w) {
        sleep->err = -ENOMEM;
        return;
    }
    wait_entry_init(&w->wait);
    w->queue = queue;
    list_add_tail(&w->node, &sleep->waiters);
    list_add_tail(&w->wait.node, &queue->waiters);
}

static poll_t poll_file(struct file *file, struct poll_table *table)
{
    if (file->f_ops->poll)
        return file->f_ops->poll(file, table);
    return (FILE_READ(file) ? POLLIN : 0) | (FILE_WRITE(file) ? POLLOUT : 0);
}

static bool poll_sched(struct poll_sleep *sleep, int *result)
{
    if (*result)
        goto done;
    if (sleep->err) {
        *result = sleep->err;
        goto done;
    }
    if (signal_pending(sleep->task)) {
        *result = -EINTR;
        goto done;
    }
    if (sleep->deadline != UINT64_MAX) {
        if (time_read() >= sleep->deadline)
            goto done;
        if (!sleep->timer.callback) {
            timer_init(&sleep->timer, current_cpu_id(), poll_timeout);
            timer_start(&sleep->timer, sleep->deadline);
        }
    }
    sched_park();
    return true;

done:
    sched_wake(sleep->task);
    preempt_enable();
    return false;
}

static void poll_finish(struct poll_sleep *sleep)
{
    struct poll_waiter *w;
    struct poll_waiter *tmp;
    unsigned long flags;

    if (sleep->timer.callback)
        timer_cancel_sync(&sleep->timer);
    list_for_each_entry_safe (w, tmp, &sleep->waiters, node) {
        spin_lock_irqsave(&w->queue->lock, flags);
        finish_wait_locked(w->queue, &w->wait);
        spin_unlock_irqrestore(&w->queue->lock, flags);
        list_del(&w->node);
        kfree(w);
    }
}

static int do_poll(struct pollfd *fds, unsigned int nfds, uint64_t deadline)
{
    struct file *files[BITS_PER_LONG];
    struct poll_sleep sleep = {
        .waiters = LIST_INIT_HEAD(sleep.waiters),
        .deadline = deadline,
        .task = current,
    };
    struct poll_table table = {.sleep = &sleep};
    struct poll_table *pt =
        (deadline != UINT64_MAX && time_read() >= deadline) ? NULL : &table;
    int ret;

    for (unsigned int i = 0; i < nfds; ++i)
        files[i] = fds[i].fd >= 0 ? fd_open(current->fdtable, fds[i].fd) : NULL;

    do {
        ret = 0;
        preempt_disable();
        sched_set_sleep(TASK_INTERRUPTIBLE);
        for (unsigned int i = 0; i < nfds; ++i) {
            short revents = 0;

            if (fds[i].fd >= 0)
                revents = files[i] ? (poll_file(files[i], pt) &
                                      (fds[i].events | POLLERR | POLLHUP))
                                   : POLLNVAL;
            fds[i].revents = revents;
            if (revents) {
                ++ret;
                pt = NULL;
            }
        }
        pt = NULL;
    } while (poll_sched(&sleep, &ret));

    poll_finish(&sleep);
    for (unsigned int i = 0; i < nfds; ++i)
        fput(files[i]);
    return ret;
}

static int do_select(unsigned int nfds, const unsigned long req[3],
                     unsigned long ready[3], uint64_t deadline)
{
    struct file *files[BITS_PER_LONG];
    unsigned long selected = req[0] | req[1] | req[2];
    struct poll_sleep sleep = {
        .waiters = LIST_INIT_HEAD(sleep.waiters),
        .deadline = deadline,
        .task = current,
    };
    struct poll_table table = {.sleep = &sleep};
    struct poll_table *pt =
        (deadline != UINT64_MAX && time_read() >= deadline) ? NULL : &table;
    unsigned int nfiles = 0;
    int ret;

    if (nfds < BITS_PER_LONG)
        selected &= BIT(nfds) - 1;
    for (unsigned long bits = selected; bits; bits &= bits - 1) {
        struct file *file = fd_open(current->fdtable, __ffs(bits));

        if (!file) {
            ret = -EBADF;
            goto out;
        }
        files[nfiles++] = file;
    }

    do {
        unsigned int i = 0;

        ret = 0;
        preempt_disable();
        sched_set_sleep(TASK_INTERRUPTIBLE);
        for (unsigned long bits = selected; bits; bits &= bits - 1) {
            unsigned long bit = BIT(__ffs(bits));
            poll_t mask = poll_file(files[i++], pt);
            unsigned long r = (mask & POLL_IN) ? (req[0] & bit) : 0;
            unsigned long w = (mask & POLL_OUT) ? (req[1] & bit) : 0;
            unsigned long e = (mask & POLL_EX) ? (req[2] & bit) : 0;

            ready[0] |= r;
            ready[1] |= w;
            ready[2] |= e;
            if (r | w | e) {
                ret += !!r + !!w + !!e;
                pt = NULL;
            }
        }
        pt = NULL;
    } while (poll_sched(&sleep, &ret));

    poll_finish(&sleep);
out:
    for (unsigned int i = 0; i < nfiles; ++i)
        fput(files[i]);
    return ret;
}

static int poll_deadline(const struct timespec64 *utmo, uint64_t *deadline)
{
    struct timespec64 ts;
    uint64_t ticks;
    int ret;

    *deadline = UINT64_MAX;
    if (!utmo)
        return 0;
    if (copy_from_user(&ts, utmo, sizeof(ts)))
        return -EFAULT;
    ret = time_ticks_from_timespec(&ts, &ticks);
    if (ret == -EOVERFLOW)
        ticks = UINT64_MAX;
    else if (ret)
        return ret;
    if (check_add_overflow(time_read(), ticks, deadline))
        *deadline = UINT64_MAX;
    return 0;
}

static int poll_swap_sigmask(const sigset_t *umask, size_t sigsetsize,
                             sigset_t *saved)
{
    struct task *task = current;
    sigset_t set;

    if (!umask)
        return 0;
    if (sigsetsize != SIGSET_SIZE)
        return -EINVAL;
    if (copy_from_user(&set, umask, sizeof(set)))
        return -EFAULT;
    spin_lock(&task->proc->lock);
    *saved = task->blocked;
    WRITE_ONCE(task->blocked, set & ~SIG_UNBLOCKMASK);
    recalc_sigpending(task);
    spin_unlock(&task->proc->lock);
    return 0;
}

static void poll_restore_sigmask(sigset_t saved, bool interrupted)
{
    struct task *task = current;

    spin_lock(&task->proc->lock);
    if (interrupted) {
        task->sigmask = saved;
        task_set_flag(task, TF_RESIGMASK);
    } else {
        WRITE_ONCE(task->blocked, saved);
        recalc_sigpending(task);
    }
    spin_unlock(&task->proc->lock);
}

DEFINE_SYSCALL(ppoll, const struct pollfd *, ufds, unsigned int, nfds,
               const struct timespec64 *, utmo, const sigset_t *, umask, size_t,
               sigsetsize)
{
    struct pollfd fds[BITS_PER_LONG];
    sigset_t saved = 0;
    uint64_t deadline;
    int ret;

    if (nfds > BITS_PER_LONG)
        return -EINVAL;
    if (nfds && copy_from_user(fds, ufds, nfds * sizeof(*fds)))
        return -EFAULT;
    ret = poll_deadline(utmo, &deadline);
    if (ret)
        return ret;
    ret = poll_swap_sigmask(umask, sigsetsize, &saved);
    if (ret)
        return ret;

    ret = do_poll(fds, nfds, deadline);

    if (umask)
        poll_restore_sigmask(saved, ret == -EINTR);
    if (ret >= 0 && nfds &&
        copy_to_user((struct pollfd *)ufds, fds, nfds * sizeof(*fds)))
        ret = -EFAULT;
    return ret;
}

DEFINE_SYSCALL(pselect6, int, nfds, unsigned long *, inp, unsigned long *, outp,
               unsigned long *, exp, struct timespec64 *, utmo, const void *,
               uarg)
{
    unsigned long *usets[3] = {inp, outp, exp};
    struct {
        const sigset_t *mask;
        size_t size;
    } arg = {0};
    unsigned long req[3] = {0};
    unsigned long ready[3] = {0};
    sigset_t saved = 0;
    uint64_t deadline;
    int ret;

    if (nfds < 0)
        return -EINVAL;
    if (uarg && copy_from_user(&arg, uarg, sizeof(arg)))
        return -EFAULT;
    ret = poll_deadline(utmo, &deadline);
    if (ret)
        return ret;
    for (int i = 0; nfds && i < 3; ++i) {
        if (usets[i] && copy_from_user(&req[i], usets[i], sizeof(req[i])))
            return -EFAULT;
    }
    ret = poll_swap_sigmask(arg.mask, arg.size, &saved);
    if (ret)
        return ret;

    ret = do_select(nfds, req, ready, deadline);

    if (arg.mask)
        poll_restore_sigmask(saved, ret == -EINTR);
    if (utmo && deadline != UINT64_MAX &&
        (ret >= 0 || ret == -EINTR || ret == -EBADF)) {
        struct timespec64 rem;
        uint64_t now = time_read();

        time_timespec_from_ticks(now < deadline ? deadline - now : 0, &rem);
        if (copy_to_user(utmo, &rem, sizeof(rem)))
            return -EFAULT;
    }
    if (ret < 0)
        return ret;
    for (int i = 0; nfds && i < 3; ++i) {
        if (usets[i] && copy_to_user(usets[i], &ready[i], sizeof(ready[i])))
            return -EFAULT;
    }
    return ret;
}
