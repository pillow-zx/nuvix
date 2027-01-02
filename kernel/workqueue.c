#define pr_fmt(fmt) "workqueue: " fmt

#include <nuvix/workqueue.h>
#include <nuvix/alloc.h>
#include <nuvix/assert.h>
#include <nuvix/compiler.h>
#include <nuvix/cpu.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/printk.h>
#include <nuvix/sched.h>
#include <nuvix/task.h>
#include <nuvix/time.h>
#include <nuvix/wait.h>
#include "internal.h"

#define WORK_PENDING  (1U << 0)
#define WORK_RUNNING  (1U << 1)
#define WORK_DRAINING (1U << 2)
#define WORK_TIMER    (1U << 3)

struct work_running {
    struct workqueue *wq;
    struct task *task;
    struct work *work;
};

struct workqueue {
    const char *name;
    DECLARE_WAIT_QUEUE(wait);
    DECLARE_WAIT_QUEUE(drain);
    struct list_head pending;
    unsigned int nr_workers;
    struct work_running workers[];
};

struct workqueue *syswq;

static void workqueue_enqueue_locked(struct workqueue *wq, struct work *work)
{
    assert_spin_locked(&wq->wait.lock);
    if (work->flags & (WORK_PENDING | WORK_DRAINING))
        return;
    work->flags |= WORK_PENDING;
    if (!(work->flags & WORK_RUNNING)) {
        list_add_tail(&work->node, &wq->pending);
        wake_up_one_locked(&wq->wait);
    }
}

static int workqueue_worker(void *arg)
{
    struct work_running *running = arg;
    struct workqueue *wq = running->wq;

    for (;;) {
        struct work *work = NULL;
        unsigned long flags;

        wait_event(&wq->wait, !list_empty(&wq->pending));

        spin_lock_irqsave(&wq->wait.lock, flags);
        if (!list_empty(&wq->pending)) {
            work = list_first_entry(&wq->pending, struct work, node);
            list_del_init(&work->node);
            work->flags = (work->flags & ~WORK_PENDING) | WORK_RUNNING;
            running->work = work;
        }
        spin_unlock_irqrestore(&wq->wait.lock, flags);

        if (!work)
            continue;

        work->fn(work);

        spin_lock_irqsave(&wq->wait.lock, flags);
        running->work = NULL;
        work->flags &= ~WORK_RUNNING;
        if (work->flags & WORK_DRAINING) {
            work->flags &= ~(WORK_PENDING | WORK_TIMER);
            spin_lock(&wq->drain.lock);
            wake_up_all_locked(&wq->drain);
            spin_unlock(&wq->drain.lock);
        } else if ((work->flags & (WORK_PENDING | WORK_TIMER)) ==
                   WORK_PENDING) {
            list_add_tail(&work->node, &wq->pending);
            wake_up_one_locked(&wq->wait);
        }
        spin_unlock_irqrestore(&wq->wait.lock, flags);
    }
    return 0;
}

struct workqueue *workqueue_create(const char *name, unsigned int nr_workers)
{
    struct workqueue *wq;
    size_t size;

    if (WARN(!name || !nr_workers, "invalid workqueue parameters\n"))
        return NULL;

    size = sizeof(*wq) + (size_t)nr_workers * sizeof(wq->workers[0]);
    wq = kmalloc(size, ALLOC_NOWAIT | ALLOC_ZERO);
    if (!wq)
        return NULL;

    wq->name = name;
    wait_queue_init(&wq->wait);
    wait_queue_init(&wq->drain);
    INIT_LIST_HEAD(&wq->pending);
    wq->nr_workers = nr_workers;

    for (unsigned int i = 0; i < nr_workers; ++i) {
        struct work_running *running = &wq->workers[i];
        struct task *task;

        running->wq = wq;
        running->work = NULL;
        task = ktask_alloc(workqueue_worker, running);
        if (!task) {
            for (unsigned int j = 0; j < i; ++j)
                task_free(wq->workers[j].task);
            kfree(wq);
            return NULL;
        }
        snprintf(task->name, sizeof(task->name), "wq/%s/%u", name, i);
        running->task = task;
    }

    for (unsigned int i = 0; i < nr_workers; ++i)
        sched_publish(wq->workers[i].task);

    return wq;
}

void workqueue_init(struct work *work, work_fn_t fn)
{
    INIT_LIST_HEAD(&work->node);
    work->flags = 0;
    work->fn = fn;
}

void workqueue_enqueue(struct workqueue *wq, struct work *work)
{
    unsigned long flags;

    spin_lock_irqsave(&wq->wait.lock, flags);
    workqueue_enqueue_locked(wq, work);
    spin_unlock_irqrestore(&wq->wait.lock, flags);
}

void workqueue_cancel(struct workqueue *wq, struct work *work)
{
    struct wait_entry wait;
    unsigned long flags;

    might_sleep();
    wait_entry_init(&wait);
    for (;;) {
        preempt_disable();
        spin_lock_irqsave(&wq->wait.lock, flags);
        spin_lock(&wq->drain.lock);
        finish_wait_locked(&wq->drain, &wait);
        spin_unlock(&wq->drain.lock);
#ifdef CONFIG_DEBUG_CONTEXT
        Assert(!(work->flags & WORK_TIMER),
               "workqueue_cancel used on active work_timeout\n");
        for (unsigned int i = 0; i < wq->nr_workers; ++i)
            Assert(!(wq->workers[i].task == current &&
                     wq->workers[i].work == work),
                   "workqueue self-cancel deadlock\n");
#endif
        if (!list_empty(&work->node)) {
            list_del_init(&work->node);
            work->flags &= ~(WORK_PENDING | WORK_DRAINING);
            break;
        }
        if (!(work->flags & WORK_RUNNING)) {
            work->flags &= ~(WORK_PENDING | WORK_DRAINING);
            break;
        }
        work->flags = (work->flags & ~WORK_PENDING) | WORK_DRAINING;
        spin_lock(&wq->drain.lock);
        prepare_to_wait_locked(&wq->drain, &wait, TASK_UNINTERRUPTIBLE);
        spin_unlock(&wq->drain.lock);
        spin_unlock_irqrestore(&wq->wait.lock, flags);
        sched_park();
    }
    spin_unlock_irqrestore(&wq->wait.lock, flags);
    preempt_enable();
}

void workqueue_timeout_fn(struct timer *timer)
{
    struct work_timeout *twork =
        container_of(timer, struct work_timeout, timer);
    struct work *work = &twork->work;
    struct workqueue *wq = READ_ONCE(twork->wq);
    unsigned long flags;

    spin_lock_irqsave(&wq->wait.lock, flags);
    if ((work->flags & WORK_TIMER) && !(work->flags & WORK_DRAINING) &&
        time_read() >= READ_ONCE(twork->timer.deadline)) {
        work->flags &= ~WORK_TIMER;
        timer_cancel_pending(timer);
        if (!(work->flags & WORK_RUNNING)) {
            list_add_tail(&work->node, &wq->pending);
            wake_up_one_locked(&wq->wait);
        }
    }
    spin_unlock_irqrestore(&wq->wait.lock, flags);
}

static bool workqueue_bind_timeout_locked(struct workqueue *wq,
                                          struct work_timeout *twork)
{
    struct workqueue *bound = READ_ONCE(twork->wq);

    assert_spin_locked(&wq->wait.lock);
    if (WARN(bound && bound != wq, "work_timeout rebound to another queue\n"))
        return false;
    if (!bound)
        WRITE_ONCE(twork->wq, wq);
    return true;
}

void workqueue_init_timeout(struct work_timeout *twork, work_fn_t fn)
{
    workqueue_init(&twork->work, fn);
    timer_init(&twork->timer, current_cpu_id(), workqueue_timeout_fn);
    twork->wq = NULL;
}

void workqueue_enqueue_timeout(struct workqueue *wq, struct work_timeout *twork,
                               uint64_t delay)
{
    struct work *work = &twork->work;
    unsigned long flags;
    uint64_t deadline;

    spin_lock_irqsave(&wq->wait.lock, flags);
    if (work->flags & (WORK_PENDING | WORK_DRAINING))
        goto unlock;
    if (!workqueue_bind_timeout_locked(wq, twork))
        goto unlock;
    if (!delay) {
        workqueue_enqueue_locked(wq, work);
        goto unlock;
    }
    if (check_add_overflow(time_read(), delay, &deadline))
        deadline = UINT64_MAX;
    work->flags |= WORK_PENDING | WORK_TIMER;
    timer_reschedule(&twork->timer, deadline);
unlock:
    spin_unlock_irqrestore(&wq->wait.lock, flags);
}

void workqueue_requeue_timeout(struct workqueue *wq, struct work_timeout *twork,
                               uint64_t delay)
{
    struct work *work = &twork->work;
    unsigned long flags;
    uint64_t deadline;

    spin_lock_irqsave(&wq->wait.lock, flags);
    if (work->flags & WORK_DRAINING)
        goto unlock;
    if (!workqueue_bind_timeout_locked(wq, twork))
        goto unlock;
    if (!delay) {
        if (work->flags & WORK_TIMER) {
            work->flags &= ~(WORK_PENDING | WORK_TIMER);
            timer_cancel_pending(&twork->timer);
        }
        workqueue_enqueue_locked(wq, work);
        goto unlock;
    }
    if (!list_empty(&work->node))
        list_del_init(&work->node);
    if (check_add_overflow(time_read(), delay, &deadline))
        deadline = UINT64_MAX;
    work->flags |= WORK_PENDING | WORK_TIMER;
    timer_reschedule(&twork->timer, deadline);
unlock:
    spin_unlock_irqrestore(&wq->wait.lock, flags);
}

void workqueue_cancel_timeout(struct workqueue *wq, struct work_timeout *twork)
{
    struct work *work = &twork->work;
    unsigned long flags;

    might_sleep();
    spin_lock_irqsave(&wq->wait.lock, flags);
    work->flags &= ~(WORK_PENDING | WORK_TIMER);
    if (!list_empty(&work->node))
        list_del_init(&work->node);
    work->flags |= WORK_DRAINING;
    spin_unlock_irqrestore(&wq->wait.lock, flags);

    timer_cancel_sync(&twork->timer);
    workqueue_cancel(wq, work);
}

static int system_wq_init(void)
{
    syswq = workqueue_create("system", MIN(nr_cpus, 2U));
    if (!syswq)
        return -ENOMEM;
    return 0;
}
MODULE_INIT(system_wq_init, MODULE_ORDER_WORKQUEUE);
