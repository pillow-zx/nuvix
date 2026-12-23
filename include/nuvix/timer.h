#ifndef _NUVIX_TIMER_H
#define _NUVIX_TIMER_H

#include <nuvix/rbtree.h>

/**
 * Lifecycle state of a kernel timer, protected by its CPU base's drain.lock.
 */
enum timer_state {
    TIMER_IDLE, /**< Not queued and not running; safe to arm or free. */
    TIMER_QUEUED, /**< Inserted in the per-CPU deadline rbtree. */
    TIMER_RUNNING, /**< Popped in timer_tick(); callback is executing. */
    TIMER_REARM, /**< Callback requested re-insertion via timer_rearm(). */
    TIMER_DRAINING, /**< Cancelled in flight; suppresses rearm and wakes waiters. */
};

/**
 * Per-CPU software timer node whose callback runs in hard IRQ context.
 */
struct timer {
    struct rb_node node; /**< Linkage in the per-CPU rbtree. */
    unsigned int cpu_id; /**< Fixed owning CPU and timer base. */
    void (*callback)(struct timer *timer); /**< Hard-IRQ expiration handler. */
    uint64_t deadline; /**< Absolute expiration in ticks. */
    uint64_t sequence; /**< Tie-breaker for equal deadlines. */
    enum timer_state state; /**< Current lifecycle state. */
};

#define TIMER_INITIALIZER(name, cb)                                            \
    {.node = {.rb_parent = &(name).node},                                      \
     .cpu_id = 0,                                                              \
     .callback = (cb),                                                         \
     .state = TIMER_IDLE}

/**
 * Initialize @p timer in TIMER_IDLE state, binding it permanently to @p cpu_id
 * and @p callback.
 *
 * @pre @p cpu_id is an online CPU; @p callback is safe in hard IRQ context.
 */
void timer_init(struct timer *timer, unsigned int cpu_id,
                void (*callback)(struct timer *timer));

/**
 * Arm @p timer to expire at absolute hardware tick @p deadline, reprogramming
 * the target CPU's hardware tick if it becomes the earliest deadline.
 *
 * @pre @p timer is in TIMER_IDLE state and stays alive until completion or
 *      timer_cancel_sync().
 */
void timer_start(struct timer *timer, uint64_t deadline);

/**
 * Request that a currently executing @p timer be re-queued for @p deadline
 * when its callback returns. Ignored if cancelled concurrently.
 *
 * @pre Called only from within @p timer->callback.
 */
void timer_rearm(struct timer *timer, uint64_t deadline);

void timer_reschedule(struct timer *timer, uint64_t deadline);

void timer_cancel_pending(struct timer *timer);

/**
 * Query how many ticks remain until @p timer expires relative to @p now.
 *
 * @return 0 if idle or draining, otherwise at least 1 tick while active.
 */
uint64_t timer_remaining(struct timer *timer, uint64_t now);

/**
 * Attempt to cancel @p timer without sleeping (IRQ-safe). Marks an in-flight
 * timer TIMER_DRAINING so it will not rearm.
 *
 * @return 1 if removed from the queue, 0 if already idle, or -EBUSY if the
 *         callback is currently running.
 */
int timer_cancel(struct timer *timer);

/**
 * Cancel @p timer and wait until any in-flight callback finishes and @p timer
 * returns to TIMER_IDLE.
 *
 * @pre Sleepable context; caller prevents concurrent timer_start().
 */
void timer_cancel_sync(struct timer *timer);

/**
 * Return the earliest queued timer deadline on the current CPU.
 *
 * @return Earliest deadline in hardware ticks, or UINT64_MAX if none queued.
 * @pre Preemption or local IRQs disabled.
 */
uint64_t timer_next_deadline(void);

/**
 * Expire all timers on the current CPU due at or before @p now and return the
 * next pending deadline.
 *
 * @return Earliest remaining deadline, or UINT64_MAX if the queue is empty.
 * @pre Hard IRQ context with local IRQs disabled.
 */
uint64_t timer_tick(uint64_t now);

#endif /* _NUVIX_TIMER_H */
