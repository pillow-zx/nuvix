#include <nuvix/cpu.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/mutex.h>
#include <nuvix/proc.h>
#include <nuvix/sched.h>
#include <nuvix/signal.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/time.h>
#include <nuvix/timer.h>
#include <nuvix/uaccess.h>
#include <nuvix/wait.h>
#include <asm/trap.h>

/*
 * ITIMER_REAL delivery uses a dedicated kernel worker instead of calling
 * send_signal() directly from itreal_callback(): proc->lock is acquired with
 * plain spin_lock() (IRQs enabled) across the kernel, so taking it from hard
 * IRQ context in timer_tick() would self-deadlock on the same CPU.
 *
 * itreal_callback() only rearms periodic timers and enqueues the proc onto
 * itreal_list (holding a proc_get() reference until itreal_worker() finishes).
 * itreal_mutex serializes setitimer/getitimer/proc_itreal_stop() so
 * timer_cancel_sync() can safely sleep without racing with another caller.
 */
static DEFINE_MUTEX(itreal_mutex);
static LIST_HEAD(itreal_list);
static DEFINE_WAIT_QUEUE(itreal_wait);

static void itreal_callback(struct timer *timer)
{
    struct proc *proc = container_of(timer, struct proc, itreal);
    uint64_t incr = READ_ONCE(proc->itreal_incr);
    unsigned long flags;

    if (incr) {
        uint64_t next;

        if (check_add_overflow(time_read(), incr, &next))
            next = UINT64_MAX;
        timer_rearm(timer, next);
    }
    spin_lock_irqsave(&itreal_wait.lock, flags);
    if (list_empty(&proc->itreal_node)) {
        proc_get(proc);
        list_add_tail(&proc->itreal_node, &itreal_list);
        wake_up_one_locked(&itreal_wait);
    }
    spin_unlock_irqrestore(&itreal_wait.lock, flags);
}

void proc_itreal_init(struct proc *proc)
{
    timer_init(&proc->itreal, current_cpu_id(), itreal_callback);
    INIT_LIST_HEAD(&proc->itreal_node);
    proc->itreal_incr = 0;
}

void proc_itreal_stop(struct proc *proc)
{
    mutex_lock(&itreal_mutex);
    timer_cancel_sync(&proc->itreal);
    WRITE_ONCE(proc->itreal_incr, 0);
    mutex_unlock(&itreal_mutex);
}

static int ticks_from_timeval(const struct timeval *tv, uint64_t *ticks)
{
    struct timespec64 ts;
    int ret;

    if (tv->tv_sec < 0 || tv->tv_usec < 0 ||
        tv->tv_usec >= (int64_t)USEC_PER_SEC)
        return -EINVAL;
    ts.tv_sec = tv->tv_sec;
    ts.tv_nsec = tv->tv_usec * (int64_t)NSEC_PER_USEC;
    ret = time_ticks_from_timespec(&ts, ticks);
    if (ret == -EOVERFLOW) {
        *ticks = UINT64_MAX;
        return 0;
    }
    return ret;
}

static void itreal_read_locked(struct proc *proc, struct itimerval *val)
{
    uint64_t rem = timer_remaining(&proc->itreal, time_read());
    uint64_t incr = READ_ONCE(proc->itreal_incr);

    if (rem) {
        time_timeval_from_ticks(rem, &val->it_value);
        /* Never report {0, 0} for an armed timer that has < 1us left. */
        if (!val->it_value.tv_sec && !val->it_value.tv_usec)
            val->it_value.tv_usec = 1;
    } else {
        val->it_value = (struct timeval){0, 0};
    }

    if (incr)
        time_timeval_from_ticks(incr, &val->it_interval);
    else
        val->it_interval = (struct timeval){0, 0};
}

DEFINE_SYSCALL(getitimer, int, which, struct itimerval *, ucurr)
{
    struct proc *proc = current->proc;
    struct itimerval curr;

    if (which != ITIMER_REAL)
        return -EINVAL;

    mutex_lock(&itreal_mutex);
    itreal_read_locked(proc, &curr);
    mutex_unlock(&itreal_mutex);

    if (copy_to_user(ucurr, &curr, sizeof(curr)))
        return -EFAULT;
    return 0;
}

DEFINE_SYSCALL(setitimer, int, which, const struct itimerval *, unew,
               struct itimerval *, uold)
{
    struct proc *proc = current->proc;
    struct itimerval new_val, old_val;
    uint64_t value_ticks, incr_ticks;
    int ret;

    if (which != ITIMER_REAL)
        return -EINVAL;
    if (copy_from_user(&new_val, unew, sizeof(new_val)))
        return -EFAULT;
    ret = ticks_from_timeval(&new_val.it_value, &value_ticks);
    if (ret)
        return ret;
    ret = ticks_from_timeval(&new_val.it_interval, &incr_ticks);
    if (ret)
        return ret;

    mutex_lock(&itreal_mutex);
    if (uold)
        itreal_read_locked(proc, &old_val);
    timer_cancel_sync(&proc->itreal);
    WRITE_ONCE(proc->itreal_incr, value_ticks ? incr_ticks : 0);
    if (value_ticks) {
        uint64_t deadline;

        if (check_add_overflow(time_read(), value_ticks, &deadline))
            deadline = UINT64_MAX;
        timer_start(&proc->itreal, deadline);
    }
    mutex_unlock(&itreal_mutex);

    if (uold && copy_to_user(uold, &old_val, sizeof(old_val)))
        return -EFAULT;
    return 0;
}

static int itreal_worker(void *arg)
{
    (void)arg;
    for (;;) {
        struct proc *proc = NULL;
        unsigned long flags;

        wait_event(&itreal_wait, !list_empty(&itreal_list));
        spin_lock_irqsave(&itreal_wait.lock, flags);
        if (!list_empty(&itreal_list)) {
            proc = list_first_entry(&itreal_list, struct proc, itreal_node);
            list_del_init(&proc->itreal_node);
        }
        spin_unlock_irqrestore(&itreal_wait.lock, flags);
        if (proc) {
            siginfo_t info = {.si_signo = SIGALRM, .si_code = SI_KERNEL};

            send_signal(proc, NULL, &info);
            proc_put(proc);
        }
    }
    return 0;
}

static int itimer_init(void)
{
    struct task *worker __free(task_put) = ktask_alloc(itreal_worker, NULL);

    if (!worker)
        return -ENOMEM;
    sched_publish(worker);
    return 0;
}
MODULE_INIT(itimer_init, 100);
