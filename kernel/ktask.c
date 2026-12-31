#include <nuvix/task.h>
#include <nuvix/errno.h>
#include <nuvix/sched.h>
#include <nuvix/assert.h>
#include "internal.h"

static __noreturn void ktask_exit(void)
{
    Assert(!current->proc, "kernel thread exit requires a kernel task\n");
    task_exit(0);
}

__noreturn void ktask_entry(struct task *prev, int (*fn)(void *), void *arg)
{
    sched_finish_switch(prev);
    preempt_enable_no_resched();
    local_irq_enable();

    (void)fn(arg);
    ktask_exit();
}

int ktask_start(int (*fn)(void *), void *arg)
{
    struct task *task __free(task_put) = ktask_alloc(fn, arg);

    if (!task)
        return -ENOMEM;
    sched_publish(task);
    return 0;
}
