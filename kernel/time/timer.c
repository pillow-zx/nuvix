#include <nuvix/timer.h>
#include <nuvix/assert.h>
#include <nuvix/cpu.h>
#include <nuvix/errno.h>
#include <nuvix/module.h>
#include <nuvix/tick.h>
#include <nuvix/wait.h>

/*
 * Per-CPU timer queue and lifecycle state machine.
 *
 * Every timer is permanently bound to timers[timer->cpu_id] and its state and
 * rbtree membership are protected by base->drain.lock (IRQ-safe). Callbacks
 * run in hard IRQ context with base->drain.lock released so they never block
 * other CPUs' timer operations.
 *
 * States:
 *   TIMER_IDLE     - Not queued and not executing; safe to re-arm or free.
 *   TIMER_QUEUED   - Inserted in base->root, ordered by (deadline, sequence).
 *   TIMER_RUNNING  - Popped in timer_tick(); callback is currently executing.
 *   TIMER_REARM    - Callback called timer_rearm(); will be re-inserted when
 *                    the callback returns unless cancelled in the meantime.
 *   TIMER_DRAINING - Cancelled while RUNNING/REARM; suppresses rearm and wakes
 *                    timer_cancel_sync() waiters once the callback returns.
 *
 * State transitions:
 *
 *                    timer_start()
 *     TIMER_IDLE ----------------------> TIMER_QUEUED
 *         ^                               |       |
 *         |  timer_cancel() (removed)     |       | due in timer_tick()
 *         +-------------------------------+       v
 *         ^                                 TIMER_RUNNING
 *         |                                   |       |
 *         | callback returns                  |       | timer_rearm()
 *         +-----------------------------------+       v
 *         |                                      TIMER_REARM --> TIMER_QUEUED
 *         |                                           |      (callback returns)
 *         | callback returns + wake(drain)            | timer_cancel()
 *         +----------- TIMER_DRAINING <---------------+
 *                       (overrides RUNNING or REARM)
 */
struct timers {
    struct wait_queue drain;
    struct rb_root root;
    struct timer *first;
    uint64_t next_sequence;
} __aligned(SMP_CACHE_BYTES);

static struct timers timers[CONFIG_NR_CPUS];

void timer_init(struct timer *timer, unsigned int cpu_id,
                void (*callback)(struct timer *timer))
{
    RB_CLEAR_NODE(&timer->node);
    timer->cpu_id = cpu_id;
    timer->callback = callback;
    timer->state = TIMER_IDLE;
}

static bool insert_timer_locked(struct timers *base, struct timer *timer,
                                uint64_t deadline)
{
    struct rb_node **link = &base->root.rb_node;
    struct rb_node *parent = NULL;
    bool first = true;

    WRITE_ONCE(timer->deadline, deadline);
    timer->sequence = base->next_sequence++;
    while (*link) {
        struct timer *queued = rb_entry(*link, struct timer, node);

        parent = *link;
        if (deadline < queued->deadline ||
            (deadline == queued->deadline &&
             timer->sequence < queued->sequence)) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            first = false;
        }
    }
    rb_link_node(&timer->node, parent, link);
    rb_insert_color(&timer->node, &base->root);
    if (first)
        base->first = timer;
    timer->state = TIMER_QUEUED;
    return first;
}

static void remove_timer_locked(struct timers *base, struct timer *timer)
{
    if (base->first == timer)
        base->first = rb_entry_safe(rb_next(&timer->node), struct timer, node);
    rb_erase(&timer->node, &base->root);
    RB_CLEAR_NODE(&timer->node);
}

void timer_start(struct timer *timer, uint64_t deadline)
{
    unsigned int cpu_id = timer->cpu_id;
    struct timers *base = &timers[cpu_id];
    unsigned long flags;
    bool first;

    spin_lock_irqsave(&base->drain.lock, flags);
    if (WARN(timer->state != TIMER_IDLE, "timer already active\n")) {
        spin_unlock_irqrestore(&base->drain.lock, flags);
        return;
    }
    first = insert_timer_locked(base, timer, deadline);
    spin_unlock_irqrestore(&base->drain.lock, flags);
    if (first) {
        preempt_disable();
        if (cpu_id == current_cpu_id())
            tick_reprogram();
        else
            IFDEF(CONFIG_SMP, cpu_send_resched(cpu_id));
        preempt_enable();
    }
}

void timer_rearm(struct timer *timer, uint64_t deadline)
{
    struct timers *base = &timers[timer->cpu_id];
    unsigned long flags;

    spin_lock_irqsave(&base->drain.lock, flags);
    if (timer->state == TIMER_RUNNING) {
        WRITE_ONCE(timer->deadline, deadline);
        timer->state = TIMER_REARM;
    }
    spin_unlock_irqrestore(&base->drain.lock, flags);
}

void timer_reschedule(struct timer *timer, uint64_t deadline)
{
    unsigned int cpu_id = timer->cpu_id;
    struct timers *base = &timers[cpu_id];
    unsigned long flags;
    bool first = false;

    spin_lock_irqsave(&base->drain.lock, flags);
    switch (timer->state) {
    case TIMER_IDLE:
        first = insert_timer_locked(base, timer, deadline);
        break;
    case TIMER_QUEUED:
        remove_timer_locked(base, timer);
        first = insert_timer_locked(base, timer, deadline);
        break;
    case TIMER_RUNNING:
    case TIMER_REARM:
        WRITE_ONCE(timer->deadline, deadline);
        timer->state = TIMER_REARM;
        break;
    case TIMER_DRAINING:
        break;
    }
    spin_unlock_irqrestore(&base->drain.lock, flags);
    if (first) {
        preempt_disable();
        if (cpu_id == current_cpu_id())
            tick_reprogram();
        else
            IFDEF(CONFIG_SMP, cpu_send_resched(cpu_id));
        preempt_enable();
    }
}

void timer_cancel_pending(struct timer *timer)
{
    struct timers *base = &timers[timer->cpu_id];
    unsigned long flags;

    spin_lock_irqsave(&base->drain.lock, flags);
    if (timer->state == TIMER_QUEUED) {
        remove_timer_locked(base, timer);
        timer->state = TIMER_IDLE;
    } else if (timer->state == TIMER_REARM) {
        timer->state = TIMER_RUNNING;
    }
    spin_unlock_irqrestore(&base->drain.lock, flags);
}

uint64_t timer_remaining(struct timer *timer, uint64_t now)
{
    struct timers *base = &timers[timer->cpu_id];
    unsigned long flags;
    uint64_t rem = 0;

    spin_lock_irqsave(&base->drain.lock, flags);
    if (timer->state == TIMER_QUEUED || timer->state == TIMER_RUNNING ||
        timer->state == TIMER_REARM)
        rem = timer->deadline > now ? timer->deadline - now : 1;
    spin_unlock_irqrestore(&base->drain.lock, flags);
    return rem;
}

static int timer_cancel_locked(struct timers *base, struct timer *timer)
{
    if (timer->state == TIMER_QUEUED) {
        remove_timer_locked(base, timer);
        timer->state = TIMER_IDLE;
        return 1;
    }
    if (timer->state == TIMER_RUNNING || timer->state == TIMER_REARM ||
        timer->state == TIMER_DRAINING) {
        timer->state = TIMER_DRAINING;
        return -EBUSY;
    }
    return 0;
}

int timer_cancel(struct timer *timer)
{
    struct timers *base = &timers[timer->cpu_id];
    unsigned long flags;
    int ret;

    spin_lock_irqsave(&base->drain.lock, flags);
    ret = timer_cancel_locked(base, timer);
    spin_unlock_irqrestore(&base->drain.lock, flags);
    return ret;
}

void timer_cancel_sync(struct timer *timer)
{
    struct timers *base = &timers[timer->cpu_id];
    struct wait_entry wait;
    unsigned long flags;

    might_sleep();
    wait_entry_init(&wait);
    for (;;) {
        preempt_disable();
        spin_lock_irqsave(&base->drain.lock, flags);
        finish_wait_locked(&base->drain, &wait);
        if (timer_cancel_locked(base, timer) != -EBUSY) {
            spin_unlock_irqrestore(&base->drain.lock, flags);
            preempt_enable();
            return;
        }
        prepare_to_wait_locked(&base->drain, &wait, TASK_UNINTERRUPTIBLE);
        spin_unlock_irqrestore(&base->drain.lock, flags);
        sched_park();
    }
}

uint64_t timer_next_deadline(void)
{
    struct timers *base = &timers[current_cpu_id()];
    uint64_t deadline;

    spin_lock(&base->drain.lock);
    deadline = base->first ? base->first->deadline : UINT64_MAX;
    spin_unlock(&base->drain.lock);
    return deadline;
}

uint64_t timer_tick(uint64_t now)
{
    struct timers *base = &timers[current_cpu_id()];
    unsigned long flags;

    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(local_irqs_disabled() && cpus[current_cpu_id()].irq_depth,
                 "timer tick outside hard IRQ context\n"));
    for (;;) {
        struct timer *timer;
        uint64_t deadline;
        bool drain;

        spin_lock_irqsave(&base->drain.lock, flags);
        timer = base->first;
        deadline = timer ? timer->deadline : UINT64_MAX;
        if (!timer || deadline > now) {
            spin_unlock_irqrestore(&base->drain.lock, flags);
            return deadline;
        }
        remove_timer_locked(base, timer);
        timer->state = TIMER_RUNNING;
        spin_unlock_irqrestore(&base->drain.lock, flags);

        timer->callback(timer);

        spin_lock_irqsave(&base->drain.lock, flags);
        if (timer->state == TIMER_REARM) {
            insert_timer_locked(base, timer, timer->deadline);
        } else {
            drain = timer->state == TIMER_DRAINING;
            timer->state = TIMER_IDLE;
            if (drain)
                wake_up_all_locked(&base->drain);
        }
        spin_unlock_irqrestore(&base->drain.lock, flags);
    }
}

static int timers_init(void)
{
    for (unsigned int cpu_id = 0; cpu_id < nr_cpus; ++cpu_id) {
        struct timers *base = &timers[cpu_id];

        wait_queue_init(&base->drain);
        base->root = RB_ROOT;
        base->first = NULL;
        base->next_sequence = 0;
    }
    return 0;
}
MODULE_INIT(timers_init, 50);
