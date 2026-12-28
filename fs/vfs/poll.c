#include <nuvix/poll.h>
#include <nuvix/alloc.h>
#include <nuvix/bitmap.h>
#include <nuvix/bitops.h>
#include <nuvix/ctypes.h>
#include <nuvix/errno.h>
#include <nuvix/fdtable.h>
#include <nuvix/fs.h>
#include <nuvix/list.h>
#include <nuvix/macro.h>
#include <nuvix/math.h>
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

#define POLL_IN          (POLLIN | POLLERR | POLLHUP)
#define POLL_OUT         (POLLOUT | POLLERR)
#define POLL_EX          POLLPRI

#define POLL_STACK_BYTES 256
#define POLL_BLOCK_BYTES 256

enum select_event {
    SELECT_READ,
    SELECT_WRITE,
    SELECT_EXCEPT,
    SELECT_EVENTS,
};

struct select_sets {
    unsigned int nfds;
    unsigned long *req[SELECT_EVENTS];
    unsigned long *ready[SELECT_EVENTS];
    unsigned long *selected;
};

struct poll_request {
    struct file **files;
    unsigned int count;
    struct pollfd *fds;
    struct select_sets *sets;
};

struct poll_waiter {
    struct wait_entry wait;
    struct wait_queue *queue;
};

struct poll_block {
    struct poll_block *prev;
    unsigned int count;

#define POLL_BLOCK_ENTRIES                                                     \
    ((POLL_BLOCK_BYTES - sizeof(struct poll_block *) - sizeof(unsigned int)) / \
     (sizeof(struct poll_waiter)))

    struct poll_waiter entries[POLL_BLOCK_ENTRIES];
};

static_assert(sizeof(struct poll_block) <= POLL_BLOCK_BYTES,
              "poll block exceeds allocation budget");

struct poll_sleep {
    struct poll_block *block;
    struct poll_block initial;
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
    struct poll_block *block;
    struct poll_waiter *w;

    assert_spin_locked(&queue->lock);
    if (!table || table->sleep->err)
        return;

    sleep = table->sleep;
    block = sleep->block;
    if (block->count && block->entries[block->count - 1].queue == queue)
        return;

    if (block->count == ARRLEN(block->entries)) {
        block = kmalloc(sizeof(*block), ALLOC_NOWAIT);
        if (!block) {
            sleep->err = -ENOMEM;
            return;
        }
        block->prev = sleep->block;
        block->count = 0;
        sleep->block = block;
    }

    w = &block->entries[block->count++];
    wait_entry_init(&w->wait);
    w->queue = queue;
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
    struct poll_block *block = sleep->block;

    if (sleep->timer.callback)
        timer_cancel_sync(&sleep->timer);
    while (block) {
        struct poll_block *prev = block->prev;

        for (unsigned int i = 0; i < block->count; i++) {
            struct poll_waiter *w = &block->entries[i];
            unsigned long flags;

            spin_lock_irqsave(&w->queue->lock, flags);
            finish_wait_locked(w->queue, &w->wait);
            spin_unlock_irqrestore(&w->queue->lock, flags);
        }
        if (block != &sleep->initial)
            kfree(block);
        block = prev;
    }
}

static int poll_scan(const struct poll_request *req, struct poll_table *pt)
{
    int ready = 0;

    for (unsigned int i = 0; i < req->count; i++) {
        struct pollfd *pfd = &req->fds[i];
        struct file *file = req->files[i];

        pfd->revents = 0;
        if (pfd->fd < 0)
            continue;
        if (!file)
            pfd->revents = POLLNVAL;
        else
            pfd->revents =
                poll_file(file, pt) & (pfd->events | POLLERR | POLLHUP);
        if (pfd->revents) {
            ready++;
            pt = NULL;
        }
    }
    return ready;
}

static int select_scan(const struct poll_request *req, struct poll_table *pt)
{
    static const poll_t masks[SELECT_EVENTS] = {
        [SELECT_READ] = POLL_IN,
        [SELECT_WRITE] = POLL_OUT,
        [SELECT_EXCEPT] = POLL_EX,
    };
    const struct select_sets *sets = req->sets;
    unsigned int i = 0;
    unsigned long fd;
    int ready = 0;

    for_each_set_bit (fd, sets->selected, sets->nfds) {
        poll_t mask = poll_file(req->files[i++], pt);

        for (unsigned int event = 0; event < SELECT_EVENTS; event++) {
            if ((mask & masks[event]) && test_bit(fd, sets->req[event])) {
                set_bit(fd, sets->ready[event]);
                ready++;
                pt = NULL;
            }
        }
    }
    return ready;
}

static int poll_wait(const struct poll_request *req, uint64_t deadline)
{
    struct poll_sleep sleep = {
        .block = &sleep.initial,
        .deadline = deadline,
        .task = current,
    };
    struct poll_table table = {.sleep = &sleep};
    struct poll_table *pt =
        (deadline != UINT64_MAX && time_read() >= deadline) ? NULL : &table;
    int ret;

    do {
        preempt_disable();
        sched_set_sleep(TASK_INTERRUPTIBLE);
        ret = req->sets ? select_scan(req, pt) : poll_scan(req, pt);
        pt = NULL;
    } while (poll_sched(&sleep, &ret));

    poll_finish(&sleep);
    return ret;
}

static int do_poll(struct poll_request req, uint64_t deadline)
{
    struct file *stack[POLL_STACK_BYTES / sizeof(struct file *)];
    struct file **heap __free(kfree) = NULL;
    unsigned int nfiles = 0;
    int ret;

    req.files = stack;
    if (req.count > ARRLEN(stack)) {
        heap = kmalloc(req.count * sizeof(*heap), ALLOC_WAIT);
        if (!heap)
            return -ENOMEM;
        req.files = heap;
    }

    if (req.sets) {
        const struct select_sets *sets = req.sets;
        unsigned long fd;

        for_each_set_bit (fd, sets->selected, sets->nfds) {
            struct file *file = fd_open(current->fdtable, fd);

            if (!file) {
                ret = -EBADF;
                goto out;
            }
            req.files[nfiles++] = file;
        }
    } else {
        for (unsigned int i = 0; i < req.count; i++) {
            int fd = req.fds[i].fd;

            req.files[nfiles++] =
                fd >= 0 ? fd_open(current->fdtable, fd) : NULL;
        }
    }

    ret = poll_wait(&req, deadline);
out:
    for (unsigned int i = 0; i < nfiles; i++)
        fput(req.files[i]);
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

static int poll_update_timeout(struct timespec64 *utmo, uint64_t deadline,
                               int ret)
{
    struct timespec64 rem;
    uint64_t now;

    if (!utmo || deadline == UINT64_MAX)
        return ret;
    if (ret < 0 && ret != -EINTR && ret != -EBADF)
        return ret;

    now = time_read();
    time_timespec_from_ticks(now < deadline ? deadline - now : 0, &rem);
    return copy_to_user(utmo, &rem, sizeof(rem)) ? -EFAULT : ret;
}

struct poll_sigmask {
    const sigset_t *mask;
    size_t size;
};

struct poll_context {
    uint64_t deadline;
    sigset_t saved;
    bool restore;
};

static int poll_begin(struct poll_context *ctx,
                      const struct timespec64 *timeout, struct poll_sigmask sig)
{
    int ret = poll_deadline(timeout, &ctx->deadline);

    if (ret)
        return ret;
    ctx->restore = sig.mask != NULL;
    return poll_swap_sigmask(sig.mask, sig.size, &ctx->saved);
}

static void poll_end(const struct poll_context *ctx, int ret)
{
    if (ctx->restore)
        poll_restore_sigmask(ctx->saved, ret == -EINTR);
}

static int poll_user(struct pollfd *ufds, unsigned int nfds, uint64_t deadline)
{
    struct pollfd stack[POLL_STACK_BYTES / sizeof(struct pollfd)];
    struct pollfd *heap __free(kfree) = NULL;
    struct poll_request req = {.fds = stack, .count = nfds};
    rlim_t limit = current->proc ? proc_rlimit(current->proc, RLIMIT_NOFILE)
                                 : NR_OPEN_RLIMIT;
    size_t bytes = nfds * sizeof(*ufds);
    int ret;

    if (nfds > limit || nfds > NR_OPEN_MAX)
        return -EINVAL;
    if (nfds > ARRLEN(stack)) {
        heap = kmalloc(bytes, ALLOC_WAIT);
        if (!heap)
            return -ENOMEM;
        req.fds = heap;
    }
    if (bytes && copy_from_user(req.fds, ufds, bytes))
        return -EFAULT;

    ret = do_poll(req, deadline);
    if (ret >= 0 && bytes && copy_to_user(ufds, req.fds, bytes))
        return -EFAULT;
    return ret;
}

static unsigned int select_merge(struct select_sets *sets)
{
    unsigned int count = 0;

    for (unsigned long i = 0; i < BITS_TO_LONGS(sets->nfds); i++) {
        unsigned long word = sets->req[SELECT_READ][i] |
                             sets->req[SELECT_WRITE][i] |
                             sets->req[SELECT_EXCEPT][i];

        sets->selected[i] = word;
        count += hweight_long(word);
    }
    return count;
}

static int select_user(unsigned int nfds,
                       unsigned long *const usets[SELECT_EVENTS],
                       uint64_t deadline)
{
    unsigned long stack[POLL_STACK_BYTES / sizeof(unsigned long)];
    unsigned long *heap __free(kfree) = NULL;
    unsigned long *bits = stack;
    struct select_sets sets;
    struct poll_request req = {.sets = &sets};
    size_t nwords, bytes, total;
    int ret;

    sets.nfds = MIN(nfds, fdtable_max_fds(current->fdtable));
    nwords = BITS_TO_LONGS(sets.nfds);
    bytes = nwords * sizeof(*bits);
    total = bytes * (ARRLEN(sets.req) + ARRLEN(sets.ready) + 1);
    if (total > sizeof(stack)) {
        heap = kmalloc(total, ALLOC_WAIT);
        if (!heap)
            return -ENOMEM;
        bits = heap;
    }

    for (unsigned int i = 0; i < SELECT_EVENTS; i++) {
        sets.req[i] = bits;
        bits += nwords;
        sets.ready[i] = bits;
        bits += nwords;

        if (!bytes)
            continue;
        if (usets[i]) {
            if (copy_from_user(sets.req[i], usets[i], bytes))
                return -EFAULT;
            sets.req[i][nwords - 1] &= BITMAP_LAST_WORD_MASK(sets.nfds);
        } else {
            bitmap_zero(sets.req[i], sets.nfds);
        }
        bitmap_zero(sets.ready[i], sets.nfds);
    }
    sets.selected = bits;
    req.count = select_merge(&sets);

    ret = do_poll(req, deadline);
    if (ret < 0 || !bytes)
        return ret;
    for (unsigned int i = 0; i < SELECT_EVENTS; i++) {
        if (usets[i] && copy_to_user(usets[i], sets.ready[i], bytes))
            return -EFAULT;
    }
    return ret;
}

DEFINE_SYSCALL(ppoll, struct pollfd *, ufds, unsigned int, nfds,
               const struct timespec64 *, utmo, const sigset_t *, umask, size_t,
               sigsetsize)
{
    struct poll_sigmask sig = {.mask = umask, .size = sigsetsize};
    struct poll_context ctx;
    int ret = poll_begin(&ctx, utmo, sig);

    if (ret)
        return ret;
    ret = poll_user(ufds, nfds, ctx.deadline);
    poll_end(&ctx, ret);
    return ret;
}

DEFINE_SYSCALL(pselect6, int, nfds, unsigned long *, inp, unsigned long *, outp,
               unsigned long *, exp, struct timespec64 *, utmo, const void *,
               uarg)
{
    unsigned long *usets[SELECT_EVENTS] = {
        [SELECT_READ] = inp,
        [SELECT_WRITE] = outp,
        [SELECT_EXCEPT] = exp,
    };
    struct poll_sigmask sig = {0};
    struct poll_context ctx;
    int ret;

    if (nfds < 0)
        return -EINVAL;
    if (uarg && copy_from_user(&sig, uarg, sizeof(sig)))
        return -EFAULT;
    ret = poll_begin(&ctx, utmo, sig);
    if (ret)
        return ret;
    ret = select_user(nfds, usets, ctx.deadline);
    poll_end(&ctx, ret);
    return poll_update_timeout(utmo, ctx.deadline, ret);
}
