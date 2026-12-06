#ifndef _KERNEL_SCHED_H
#define _KERNEL_SCHED_H

#include <nuvix/sched.h>
#include <nuvix/spinlock.h>

/** Per-CPU scheduler runqueue. */
struct rq {
    spinlock_t lock; /**< Protects runqueue state, task->state, and sched. */
    struct task *curr; /**< Currently running task on this CPU. */
    struct task *idle; /**< Permanent idle task for this CPU. */
    /** CPU root mm reference; NULL denotes the permanent kernel root. */
    struct mm_struct *active_mm;
    /** Previous active_mm handed to sched_finish_switch() to drop after unlock. */
    struct mm_struct *prev_mm;
    /** Runnable task count; includes ordinary curr, never idle. */
    atomic_t nr_runnable;
    IFDEF(CONFIG_PROC_FS, uint64_t nr_switches); /**< Total context switches. */
    struct sched_rq sched; /**< Policy-owned per-CPU scheduling state. */
} __aligned(SMP_CACHE_BYTES);

extern struct rq runqueues[CONFIG_NR_CPUS];

/** Return the runqueue for CPU @p cpu_id. */
static inline struct rq *cpu_rq(unsigned int cpu_id)
{
    return &runqueues[cpu_id];
}

/**
 * Return the current CPU's runqueue.
 * @pre Current task is bound to a CPU and cannot migrate across the call.
 */
static inline struct rq *this_rq(void)
{
    return cpu_rq(current_cpu_id());
}

/*
 * Scheduler policy contract.
 *
 * Core owns rq->lock, rq->curr, rq->idle, rq->nr_runnable, task->state,
 * idle resched marking, cross-CPU IPIs, and timer reprogramming.
 * A policy owns rq->sched, task->node, ready-queue ordering, and marking
 * TF_NEED_RESCHED on an ordinary rq->curr when preemption is due.
 */

/**
 * Initialize global policy state.
 * @pre Boot-only, called once after time_init() and before sched_policy_rq_init().
 */
void sched_policy_init(void);

/**
 * Initialize policy-owned state in @p rq.
 * @pre Boot-only, called once per runqueue during sched_init().
 */
void sched_policy_rq_init(struct rq *rq);

/**
 * Initialize policy-owned state in @p task.
 * @pre Called once on a TASK_NEW task before it is ever enqueued; rq->lock need
 *      not be held.
 */
void sched_policy_task_init(struct task *task);

/**
 * Add a newly runnable task to @p rq and check if it should preempt rq->curr.
 * @param now Current monotonic time in ticks.
 * @pre rq->lock held with local IRQs disabled; @p task is neither rq->idle nor
 *      already queued.
 */
void sched_policy_enqueue(struct rq *rq, struct task *task, uint64_t now);

/**
 * Return the still-runnable outgoing task @p prev to @p rq before selection.
 * @pre rq->lock held with local IRQs disabled; @p prev != rq->idle and is not
 *      already queued.
 */
void sched_policy_requeue(struct rq *rq, struct task *prev);

/**
 * Remove and return the next runnable task to run on @p rq.
 * @param now Current monotonic time in ticks.
 * @return Selected task, or NULL if none is queued (core falls back to rq->idle).
 * @pre rq->lock held with local IRQs disabled.
 */
struct task *sched_policy_dequeue(struct rq *rq, uint64_t now);

/**
 * Remove and return a waiting task from @p rq for cross-CPU migration without
 * updating @p rq's running slice or deadline.
 * @return Stolen waiting task (never rq->curr or rq->idle), or NULL if none
 *         is queued.
 * @pre rq->lock held with local IRQs disabled.
 */
struct task *sched_policy_steal(struct rq *rq);

/**
 * Query when @p rq next needs a scheduling tick.
 * @return Next absolute tick deadline, or UINT64_MAX if no timer is needed.
 * @pre rq->lock held with local IRQs disabled.
 */
uint64_t sched_policy_deadline(const struct rq *rq);

/**
 * Process a scheduling tick on @p rq and mark rq->curr for resched if due.
 * @param now Current monotonic time in ticks.
 * @return Next absolute tick deadline, or UINT64_MAX if no timer is needed.
 * @pre rq->lock held with local IRQs disabled.
 */
uint64_t sched_policy_tick(struct rq *rq, uint64_t now);

/**
 * Handle a voluntary yield by rq->curr on @p rq and mark it for resched if
 * another runnable task should run next.
 * @pre rq->lock held with local IRQs disabled; rq->curr != rq->idle.
 */
void sched_policy_yield(struct rq *rq);

#endif /* _KERNEL_SCHED_H */
