#include <nuvix/cpu.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/mutex.h>
#include <nuvix/proc.h>
#include <nuvix/signal.h>
#include <nuvix/syscall.h>
#include <nuvix/task.h>
#include <nuvix/time.h>
#include <nuvix/timer.h>
#include <nuvix/uaccess.h>
#include <nuvix/workqueue.h>
#include <asm/trap.h>
#include "../internal.h"

static DEFINE_MUTEX(itreal_mutex);

static void itreal_work_fn(struct work *work)
{
    struct proc *proc = container_of(work, struct proc, itreal_work);
    siginfo_t info = {.si_signo = SIGALRM, .si_code = SI_KERNEL};

    send_signal(proc, NULL, &info);
}

static void itreal_callback(struct timer *timer)
{
    struct proc *proc = container_of(timer, struct proc, itreal);
    uint64_t incr = READ_ONCE(proc->itreal_incr);

    if (incr) {
        uint64_t next;

        if (check_add_overflow(time_read(), incr, &next))
            next = UINT64_MAX;
        timer_rearm(timer, next);
    }
    workqueue_enqueue(syswq, &proc->itreal_work);
}

void proc_itreal_init(struct proc *proc)
{
    timer_init(&proc->itreal, current_cpu_id(), itreal_callback);
    workqueue_init(&proc->itreal_work, itreal_work_fn);
    proc->itreal_incr = 0;
}

void proc_itreal_stop(struct proc *proc)
{
    mutex_lock(&itreal_mutex);
    timer_cancel_sync(&proc->itreal);
    WRITE_ONCE(proc->itreal_incr, 0);
    mutex_unlock(&itreal_mutex);
    workqueue_cancel(syswq, &proc->itreal_work);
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
