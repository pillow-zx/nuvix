#include <nuvix/assert.h>
#include <nuvix/errno.h>
#include <nuvix/tick.h>
#include <nuvix/time.h>
#include <nuvix/mm.h>
#include <nuvix/pgtable.h>
#include <nuvix/proc.h>
#include <nuvix/trace.h>

#include "sched.h"

struct rq runqueues[CONFIG_NR_CPUS];

IFDEF(CONFIG_SMP, static DEFINE_SPINLOCK(placement_lock));
IFDEF(CONFIG_SMP, static unsigned int next_cpu);

#ifdef CONFIG_DEBUG_CONTEXT
bool sched_is_idle(void)
{
    return current == this_rq()->idle;
}
#endif

#ifdef CONFIG_PROC_FS
void sched_stats(uint64_t *switches, unsigned int *runnable)
{
    *switches = 0;
    *runnable = 0;
    for (unsigned int id = 0; id < nr_cpus; ++id) {
        struct rq *rq = cpu_rq(id);

        *switches += READ_ONCE(rq->nr_switches);
        *runnable += atomic_read(&rq->nr_runnable);
    }
}
#endif

#ifdef CONFIG_SMP
static unsigned int select_cpu(void)
{
    unsigned int cpu_id = next_cpu;
    unsigned int selected = cpu_id;
    int32_t least = atomic_read(&cpu_rq(cpu_id)->nr_runnable);

    for (unsigned int i = 1; i < nr_cpus; ++i) {
        int32_t load;

        if (++cpu_id == nr_cpus)
            cpu_id = 0;
        load = atomic_read(&cpu_rq(cpu_id)->nr_runnable);
        if (load < least) {
            selected = cpu_id;
            least = load;
        }
    }
    next_cpu = selected + 1;
    if (next_cpu == nr_cpus)
        next_cpu = 0;
    return selected;
}
#endif

void sched_init(void)
{
#ifdef CONFIG_SMP
    spin_lock_init(&placement_lock);
    next_cpu = 0;
#endif
    sched_policy_init();
    for (unsigned int cpu_id = 0; cpu_id < nr_cpus; ++cpu_id) {
        struct rq *rq = cpu_rq(cpu_id);

        spin_lock_init(&rq->lock);
        rq->curr = NULL;
        rq->idle = NULL;
        rq->active_mm = NULL;
        rq->prev_mm = NULL;
        atomic_set(&rq->nr_runnable, 0);
        sched_policy_rq_init(rq);
    }
}

void sched_init_idle(unsigned int cpu_id, struct task *idle)
{
    struct rq *rq = cpu_rq(cpu_id);

    Assert(!rq->idle && idle->state == TASK_NEW && !idle->proc,
           "idle registration requires an unregistered NEW kernel task\n");
    task_get(idle);
    idle->cpu_id = cpu_id;
    idle->state = TASK_RUNNABLE;
    task_set_need_resched(idle, false);
    sched_policy_task_init(idle);
    rq->idle = idle;
    rq->curr = idle;
}

static bool sched_enqueue_locked(struct rq *rq, struct task *task)
{
    uint64_t old_deadline = sched_policy_deadline(rq);
    bool need_timer;

    sched_policy_enqueue(rq, task, time_read());
    if (rq->curr == rq->idle)
        task_set_need_resched(rq->curr, true);
    atomic_inc(&rq->nr_runnable);
    need_timer = !task_need_resched(rq->curr) &&
                 sched_policy_deadline(rq) != old_deadline;
#ifdef CONFIG_SMP
    if (task->cpu_id != current_cpu_id()) {
        if (need_timer || task_need_resched(rq->curr))
            cpu_send_resched(task->cpu_id);
        return false;
    }
#endif
    return need_timer;
}

void sched_publish(struct task *task)
{
    struct rq *rq;
    unsigned int cpu_id;
    unsigned long flags, rq_flags;
    bool reprogram;

    Assert(task->state == TASK_NEW, "task already published\n");
    sched_policy_task_init(task);
#ifdef CONFIG_SMP
    spin_lock_irqsave(&placement_lock, flags);
    cpu_id = select_cpu();
#else
    flags = local_irq_save();
    preempt_disable();
    cpu_id = 0;
#endif
    rq = cpu_rq(cpu_id);
    spin_lock_irqsave(&rq->lock, rq_flags);
    WRITE_ONCE(task->cpu_id, cpu_id);
    task_get(task);
    task->state = TASK_RUNNABLE;
    reprogram = sched_enqueue_locked(rq, task);
    spin_unlock_irqrestore(&rq->lock, rq_flags);
#ifdef CONFIG_SMP
    spin_unlock_irqrestore(&placement_lock, flags);
#else
    local_irq_restore(flags);
    preempt_enable();
#endif
    if (reprogram)
        tick_reprogram();
}

static void kick_task(struct task *task)
{
#ifdef CONFIG_SMP
    unsigned int cpu_id;

    preempt_disable();
    cpu_id = READ_ONCE(task->cpu_id);
    if (cpu_id != TASK_CPU_NONE && cpu_id != current_cpu_id() &&
        READ_ONCE(cpu_rq(cpu_id)->curr) == task)
        cpu_send_resched(cpu_id);
    preempt_enable();
#else
    (void)task;
#endif
}

static bool wake_task(struct task *task, unsigned int states)
{
    unsigned int cpu_id = READ_ONCE(task->cpu_id);
    struct rq *rq;
    unsigned long flags;
    bool woke = false;
    bool reprogram = false;

    if (cpu_id == TASK_CPU_NONE)
        return false;
    rq = cpu_rq(cpu_id);
    spin_lock_irqsave(&rq->lock, flags);
    if (states & task->state) {
        IFDEF(CONFIG_TRACE_CPURING, unsigned int old_state = task->state);
        task->state = TASK_RUNNABLE;
        if (rq->curr != task)
            reprogram = sched_enqueue_locked(rq, task);
        IFDEF(CONFIG_TRACE_CPURING, trace_wake(task, old_state));
        woke = true;
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    if (reprogram)
        tick_reprogram();
    return woke;
}

bool sched_wake(struct task *task)
{
    return wake_task(task, TASK_NORMAL | TASK_KILLABLE);
}

bool sched_wake_interruptible(struct task *task)
{
    return wake_task(task, TASK_INTERRUPTIBLE);
}

bool sched_wake_signal(struct task *task, int sig)
{
    unsigned int states = TASK_INTERRUPTIBLE;
    bool woke;

    if (sig == SIGKILL)
        states |= TASK_KILLABLE | TASK_STOPPED;
    woke = wake_task(task, states);
    if (!woke && (SIG_STOPMASK & sigmask(sig)))
        kick_task(task);
    return woke;
}

void sched_wake_group_exit(struct task *task)
{
    wake_task(task, TASK_INTERRUPTIBLE | TASK_KILLABLE | TASK_STOPPED);
}

void sched_wake_stop(struct task *task)
{
    if (!wake_task(task, TASK_INTERRUPTIBLE))
        kick_task(task);
}

bool sched_resume(struct task *task)
{
    return wake_task(task, TASK_STOPPED);
}

void sched_stop_unlock(void)
{
    struct rq *rq = this_rq();
    struct proc *proc = current->proc;
    unsigned long flags;
    bool stopped;

    assert_spin_locked(&proc->lock);
    preempt_disable();
    spin_lock_irqsave(&rq->lock, flags);
    current->state = TASK_STOPPED;
    spin_unlock_irqrestore(&rq->lock, flags);
    stopped = proc_finish_stop_locked(current);
    recalc_sigpending(current);
    spin_unlock(&proc->lock);
    if (stopped)
        wake_child_waiters();
    sched_park();
}

void sched_set_sleep(unsigned int state)
{
    struct rq *rq = this_rq();
    unsigned long flags;

    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(preempt_count() >= 1 && current != rq->idle &&
                     (state == TASK_INTERRUPTIBLE ||
                      state == TASK_UNINTERRUPTIBLE || state == TASK_KILLABLE),
                 "invalid sleep registration context\n"));
    spin_lock_irqsave(&rq->lock, flags);
    rq->curr->state = state;
    spin_unlock_irqrestore(&rq->lock, flags);
}

void switch_mm(struct mm_struct *mm)
{
    struct rq *rq = this_rq();
    struct mm_struct *old __free(mm_put) = NULL;
    struct mm_struct *active __free(mm_drop) = NULL;
    unsigned long flags;

    spin_lock_irqsave(&rq->lock, flags);
    old = current->mm;
    active = rq->active_mm;
    current->mm = mm;
    mm_grab(mm);
    pgtable_switch(active, mm);
    rq->active_mm = mm;
    spin_unlock_irqrestore(&rq->lock, flags);
}

static struct task *sched_prepare_switch_locked(struct rq *rq, bool rotate)
{
    struct task *prev = rq->curr;
    struct task *next;
    struct mm_struct *mm;
    uint64_t now;

    assert_spin_locked(&rq->lock);
    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(local_irqs_disabled() && preempt_count() == 1,
                 "invalid scheduling context\n"));
    if (signal_pending_state(prev->state, prev))
        prev->state = TASK_RUNNABLE;
    if (prev->state != TASK_RUNNABLE) {
        atomic_dec(&rq->nr_runnable);
    } else if (prev != rq->idle) {
        if (!rotate && !task_need_resched(prev))
            return prev;
        sched_policy_requeue(rq, prev);
    }

    now = time_read();
    task_set_need_resched(prev, false);
    next = sched_policy_dequeue(rq, now);
    if (!next)
        next = rq->idle;
    if (next == prev)
        return prev;

    mm = next->mm;
    if (mm != rq->active_mm) {
        if (mm)
            mm_grab(mm);
        pgtable_switch(rq->active_mm, mm);
        rq->prev_mm = rq->active_mm;
        rq->active_mm = mm;
    }
    rq->curr = next;
    IFDEF(CONFIG_TRACE_CPURING, trace_switch(next, prev->state));
    __spin_handoff(&rq->lock, next);
    return next;
}

void sched_finish_switch(struct task *prev)
{
    struct rq *rq = this_rq();
    bool zombie = prev->state == TASK_ZOMBIE;
    struct mm_struct *mm __free(mm_drop) = NULL;

    assert_spin_locked(&rq->lock);
    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(local_irqs_disabled() && preempt_count() == 1,
                 "invalid switch finish context\n"));
    Assert(prev != rq->curr, "switch finish requires a real switch\n");
    IFDEF(CONFIG_PROC_FS, WRITE_ONCE(rq->nr_switches, rq->nr_switches + 1));
    mm = move(rq->prev_mm);
    __spin_unlock(&rq->lock);
    tick_reprogram();
    if (zombie)
        task_finish_exit(prev);
}

__noreturn void sched_exit(void)
{
    struct rq *rq = this_rq();
    struct task *prev = current;
    struct task *next;

    local_irq_disable();
    __spin_lock(&rq->lock);
    Assert(prev != rq->idle, "idle cannot exit\n");
    Assert(!prev->mm && !prev->fdtable,
           "task resources must be detached before scheduler exit\n");
    prev->state = TASK_ZOMBIE;
    next = sched_prepare_switch_locked(rq, false);
    (void)switch_to(prev, next);
    panic("dead task resumed\n");
}

void sched_switch(bool rotate)
{
    unsigned long flags = local_irq_save();
    struct rq *rq = this_rq();
    uint64_t old_deadline;
    struct task *prev;
    struct task *next;

    IFDEF(CONFIG_DEBUG_CONTEXT, Assert(!cpus[current_cpu_id()].irq_depth,
                                       "scheduling in hard IRQ context\n"));
    __spin_lock(&rq->lock);
    old_deadline = sched_policy_deadline(rq);
    prev = rq->curr;
    next = sched_prepare_switch_locked(rq, rotate);
    if (prev != next) {
        prev = switch_to(prev, next);
        sched_finish_switch(prev);
    } else {
        bool reprogram = sched_policy_deadline(rq) != old_deadline;

        __spin_unlock(&rq->lock);
        if (reprogram)
            tick_reprogram();
    }
    local_irq_restore(flags);
    preempt_enable_no_resched();
}

void preempt_schedule(void)
{
    do {
        preempt_disable();
        sched_switch(false);
    } while (task_need_resched(current));
}

void sched_park(void)
{
    struct task *task = current;

    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(preempt_count() == 1 && !local_irqs_disabled() &&
                     !cpus[current_cpu_id()].irq_depth &&
                     current != this_rq()->idle,
                 "invalid park context\n"));
    if (task->proc &&
        (READ_ONCE(task->state) & (TASK_UNINTERRUPTIBLE | TASK_KILLABLE))) {
        spin_lock(&task->proc->lock);
        recalc_sigpending(task);
        spin_unlock(&task->proc->lock);
    }
    sched_switch(false);
    if (preemptible() && task_need_resched(current))
        preempt_schedule();
}

uint64_t sched_next_deadline(void)
{
    struct rq *rq = this_rq();
    uint64_t deadline;

    __spin_lock(&rq->lock);
    deadline = sched_policy_deadline(rq);
    __spin_unlock(&rq->lock);
    return deadline;
}

uint64_t sched_tick(uint64_t now)
{
    struct rq *rq = this_rq();
    uint64_t deadline;

    __spin_lock(&rq->lock);
    deadline = sched_policy_tick(rq, now);
    __spin_unlock(&rq->lock);
    return deadline;
}

void sched_irq_exit(void)
{
    if (preempt_count() || !task_need_resched(current))
        return;
    preempt_disable();
    sched_switch(false);
}

__noreturn void sched_task(void)
{
    struct rq *rq = this_rq();

    IFDEF(CONFIG_DEBUG_CONTEXT,
          Assert(current == rq->idle && preempt_count() == INIT_PREEMPT_COUNT,
                 "invalid idle entry\n"));
    for (;;) {
        bool work;

        local_irq_disable();
        IFDEF(CONFIG_SMP, (void)cpu_handle_ipi());
        __spin_lock(&rq->lock);
        work = atomic_read(&rq->nr_runnable) > 0 || task_need_resched(rq->curr);
        __spin_unlock(&rq->lock);
        if (work) {
            sched_switch(false);
            preempt_disable();
            continue;
        }
        tick_reprogram();
        arch_cpu_idle();
        local_irq_enable();
    }
}
