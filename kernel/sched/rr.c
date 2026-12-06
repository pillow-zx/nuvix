/**
 * @file
 * Round-Robin scheduling policy.
 *
 * Waiting tasks are kept in FIFO order (rq->sched.list) and each selected task
 * receives a fixed CONFIG_SCHED_QUANTUM_MS slice armed on dequeue. When a task
 * runs alone, no timer is armed; its deadline is checked lazily if another task
 * becomes runnable before it yields.
 */

#include <nuvix/assert.h>
#include <nuvix/time.h>

#include "sched.h"

static uint64_t quantum_ticks;

void sched_policy_init(void)
{
    quantum_ticks = time_ticks_from_ms(CONFIG_SCHED_QUANTUM_MS);
}

void sched_policy_rq_init(struct rq *rq)
{
    INIT_LIST_HEAD(&rq->sched.list);
    rq->sched.deadline = 0;
}

void sched_policy_task_init(struct task *task)
{
    INIT_LIST_HEAD(&task->node.link);
}

void sched_policy_enqueue(struct rq *rq, struct task *task, uint64_t now)
{
    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(list_empty(&task->node.link) && task != rq->idle,
                 "cannot enqueue an idle or queued task\n"));
    /* Catch up if rq->curr already outran its slice while running alone. */
    if (rq->curr != rq->idle && list_empty(&rq->sched.list) &&
        now >= rq->sched.deadline)
        task_set_need_resched(rq->curr);
    list_add_tail(&task->node.link, &rq->sched.list);
}

void sched_policy_requeue(struct rq *rq, struct task *prev)
{
    IFDEF(CONFIG_DEBUG_CONTEXT, Assert(list_empty(&prev->node.link),
                                       "cannot requeue a queued task\n"));
    list_add_tail(&prev->node.link, &rq->sched.list);
}

struct task *sched_policy_dequeue(struct rq *rq, uint64_t now)
{
    struct task *task;

    if (list_empty(&rq->sched.list))
        return NULL;
    task = list_first_entry(&rq->sched.list, struct task, node.link);
    list_del_init(&task->node.link);
    rq->sched.deadline = now + quantum_ticks;
    return task;
}

struct task *sched_policy_steal(struct rq *rq)
{
    struct task *task;

    if (list_empty(&rq->sched.list))
        return NULL;
    task = list_first_entry(&rq->sched.list, struct task, node.link);
    list_del_init(&task->node.link);
    return task;
}

uint64_t sched_policy_deadline(const struct rq *rq)
{
    if (rq->curr != rq->idle && !list_empty(&rq->sched.list) &&
        !task_need_resched(rq->curr))
        return rq->sched.deadline;
    return UINT64_MAX;
}

uint64_t sched_policy_tick(struct rq *rq, uint64_t now)
{
    if (rq->curr != rq->idle && !list_empty(&rq->sched.list)) {
        if (now >= rq->sched.deadline) {
            task_set_need_resched(rq->curr);
            return UINT64_MAX;
        }
        if (!task_need_resched(rq->curr))
            return rq->sched.deadline;
    }
    return UINT64_MAX;
}

void sched_policy_yield(struct rq *rq)
{
    if (!list_empty(&rq->sched.list))
        task_set_need_resched(rq->curr);
}
