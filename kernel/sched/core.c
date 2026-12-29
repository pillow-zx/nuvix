#include <nuvix/assert.h>
#include <nuvix/bitmap.h>
#include <nuvix/errno.h>
#include <nuvix/pid.h>
#include <nuvix/tick.h>
#include <nuvix/time.h>
#include <nuvix/mm.h>
#include <nuvix/pmap.h>
#include <nuvix/proc.h>
#include <nuvix/procfs.h>
#include <nuvix/module.h>
#include <nuvix/syscall.h>
#include <nuvix/trace.h>
#include <nuvix/uaccess.h>
#include <asm/trap.h>

#include "sched.h"

struct rq runqueues[CONFIG_NR_CPUS];

#ifdef CONFIG_SMP
#define SCHED_STEAL_MAX 4U
static atomic_t nextcpu = ATOMIC_INIT(0);
#endif

#ifdef CONFIG_DEBUG_CONTEXT
bool sched_is_idle(void)
{
    return current == this_rq()->idle;
}
#endif

#ifdef CONFIG_PROC_FS
static int stat_show(struct procfs_buf *buf, void *data)
{
    uint64_t switches = 0;
    unsigned int runnable = 0;

    (void)data;
    for (unsigned int id = 0; id < nr_cpus; ++id) {
        struct rq *rq = cpu_rq(id);

        switches += READ_ONCE(rq->nr_switches);
        runnable += atomic_read(&rq->nr_runnable);
    }
    procfs_printf(buf, "ctxt %llu\n", (unsigned long long)switches);
    procfs_printf(buf, "processes %llu\n",
                  (unsigned long long)pid_procs_created());
    procfs_printf(buf, "procs_running %u\n", runnable);
    return 0;
}

PROC_FILE_INIT(stat, 0444, stat_show);
#endif

#ifdef CONFIG_SMP
static inline void double_rq_lock(struct rq *rq1, struct rq *rq2)
{
    Assert(rq1 != rq2, "double lock on same rq\n");
    if (rq1 < rq2) {
        __spin_lock(&rq1->lock);
        __spin_lock(&rq2->lock);
    } else {
        __spin_lock(&rq2->lock);
        __spin_lock(&rq1->lock);
    }
}

static inline void double_rq_unlock(struct rq *rq1, struct rq *rq2)
{
    __spin_unlock(&rq1->lock);
    __spin_unlock(&rq2->lock);
}

static unsigned int select_cpu(void)
{
    unsigned int nr = online_cpus();
    unsigned int cpu_id, selected;
    int32_t least;

    if (nr == 1)
        return 0;
    cpu_id = (unsigned int)atomic_fetch_add_relaxed(1, &nextcpu) % nr;
    selected = cpu_id;
    least = atomic_read(&cpu_rq(cpu_id)->nr_runnable);

    for (unsigned int i = 1; i < nr && least > 0; ++i) {
        int32_t load;

        if (++cpu_id == nr)
            cpu_id = 0;
        load = atomic_read(&cpu_rq(cpu_id)->nr_runnable);
        if (load < least) {
            selected = cpu_id;
            least = load;
        }
    }
    return selected;
}

static unsigned int select_wake_cpu(unsigned int prev_cpu)
{
    unsigned int nr = online_cpus();
    int32_t prev_load = atomic_read(&cpu_rq(prev_cpu)->nr_runnable);
    unsigned int best_cpu = prev_cpu;
    int32_t best_load = prev_load;
    unsigned int start;

    if (nr <= 1 || prev_load == 0)
        return prev_cpu;

    start = current_cpu_id();
    for (unsigned int i = 0; i < nr; ++i) {
        unsigned int cpu_id = (start + i) % nr;
        int32_t load;

        if (cpu_id == prev_cpu)
            continue;
        load = atomic_read(&cpu_rq(cpu_id)->nr_runnable);
        if (load < best_load) {
            best_load = load;
            best_cpu = cpu_id;
            if (best_load == 0)
                break;
        }
    }

    if (best_load == 0 || prev_load >= best_load + 2)
        return best_cpu;
    return prev_cpu;
}
#endif

static struct rq *task_rq_lock(struct task *task, unsigned long *flags)
{
    for (;;) {
        unsigned int cpu_id = READ_ONCE(task->cpu_id);
        struct rq *rq;

        if (cpu_id == TASK_CPU_NONE)
            return NULL;
        rq = cpu_rq(cpu_id);
        spin_lock_irqsave(&rq->lock, *flags);
        if (READ_ONCE(task->cpu_id) == cpu_id)
            return rq;
        spin_unlock_irqrestore(&rq->lock, *flags);
    }
}

void sched_init(void)
{
    IFDEF(CONFIG_SMP, atomic_set(&nextcpu, 0));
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
    sched_init_idle(0, &boot_task);
}

void sched_init_idle(unsigned int cpu_id, struct task *idle)
{
    struct rq *rq = cpu_rq(cpu_id);

    Assert(!rq->idle && idle->state == TASK_NEW && !idle->proc,
           "idle registration requires an unregistered NEW kernel task\n");
    task_get(idle);
    idle->cpu_id = cpu_id;
    idle->state = TASK_RUNNABLE;
    task_clr_need_resched(idle);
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
        task_set_need_resched(rq->curr);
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
    unsigned long flags;
    bool reprogram;

    Assert(task->state == TASK_NEW, "task already published\n");
    sched_policy_task_init(task);
#ifdef CONFIG_SMP
    cpu_id = select_cpu();
#else
    cpu_id = 0;
#endif
    rq = cpu_rq(cpu_id);
    spin_lock_irqsave(&rq->lock, flags);
    WRITE_ONCE(task->cpu_id, cpu_id);
    task_get(task);
    task->state = TASK_RUNNABLE;
    reprogram = sched_enqueue_locked(rq, task);
    spin_unlock_irqrestore(&rq->lock, flags);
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
    unsigned long flags;
    bool reprogram = false;

    for (;;) {
        struct rq *rq = task_rq_lock(task, &flags);

        if (!rq)
            return false;
        if (!(states & task->state)) {
            spin_unlock_irqrestore(&rq->lock, flags);
            return false;
        }
#ifdef CONFIG_SMP
        if (rq->curr != task) {
            unsigned int cpu_id = READ_ONCE(task->cpu_id);
            unsigned int dst_cpu = select_wake_cpu(cpu_id);

            if (dst_cpu != cpu_id) {
                struct rq *dst_rq = cpu_rq(dst_cpu);
                struct rq *target_rq = rq;
                bool relocked = false;
                int32_t old_load, dst_load;

                if (rq < dst_rq) {
                    __spin_lock(&dst_rq->lock);
                } else if (!__spin_trylock(&dst_rq->lock)) {
                    __spin_unlock(&rq->lock);
                    double_rq_lock(rq, dst_rq);
                    relocked = true;
                }
                if (relocked && (READ_ONCE(task->cpu_id) != cpu_id ||
                                 !(states & task->state) || rq->curr == task)) {
                    __spin_unlock(&dst_rq->lock);
                    spin_unlock_irqrestore(&rq->lock, flags);
                    continue;
                }
                old_load = atomic_read(&rq->nr_runnable);
                dst_load = atomic_read(&dst_rq->nr_runnable);
                if (old_load > 0 &&
                    (dst_load == 0 || old_load >= dst_load + 2)) {
                    WRITE_ONCE(task->cpu_id, dst_cpu);
                    target_rq = dst_rq;
                }
                IFDEF(CONFIG_TRACE_CPURING,
                      unsigned int old_state = task->state);
                task->state = TASK_RUNNABLE;
                reprogram = sched_enqueue_locked(target_rq, task);
                IFDEF(CONFIG_TRACE_CPURING, trace_wake(task, old_state));
                __spin_unlock(&dst_rq->lock);
                spin_unlock_irqrestore(&rq->lock, flags);
                break;
            }
        }
#endif
        IFDEF(CONFIG_TRACE_CPURING, unsigned int old_state = task->state);
        task->state = TASK_RUNNABLE;
        if (rq->curr != task)
            reprogram = sched_enqueue_locked(rq, task);
        IFDEF(CONFIG_TRACE_CPURING, trace_wake(task, old_state));
        spin_unlock_irqrestore(&rq->lock, flags);
        break;
    }

    if (reprogram)
        tick_reprogram();
    return true;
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
    struct mm_struct *old __free(mm_put) = NULL;
    struct mm_struct *active __free(mm_drop) = NULL;
    struct rq *rq;
    unsigned long flags;

    preempt_disable();
    rq = this_rq();
    flags = local_irq_save();
    __spin_lock(&rq->lock);
    old = current->mm;
    active = rq->active_mm;
    current->mm = mm;
    mm_grab(mm);
    pmap_switch(active ? &active->pmap : NULL, &mm->pmap);
    rq->active_mm = mm;
    __spin_unlock(&rq->lock);
    local_irq_restore(flags);
    preempt_enable();
}

static struct task *sched_prepare_switch_locked(struct rq *rq)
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
        if (!task_need_resched(prev))
            return prev;
        sched_policy_requeue(rq, prev);
    }

    now = time_read();
    task_clr_need_resched(prev);
    next = sched_policy_dequeue(rq, now);
    if (!next)
        next = rq->idle;
    if (next == prev)
        return prev;

    if (prev != rq->idle)
        WRITE_ONCE(prev->stime, prev->stime + (now - prev->acct_stamp));
    next->acct_stamp = now;

    mm = next->mm;
    if (mm && mm != rq->active_mm) {
        mm_grab(mm);
        pmap_switch(rq->active_mm ? &rq->active_mm->pmap : NULL, &mm->pmap);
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
    next = sched_prepare_switch_locked(rq);
    (void)switch_to(prev, next);
    panic("dead task resumed\n");
}

static void sched_switch(void)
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
    next = sched_prepare_switch_locked(rq);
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
        sched_switch();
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
    sched_switch();
    if (task_need_resched(current))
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
    sched_switch();
}

#ifdef CONFIG_SMP
static bool idle_balance(struct rq *dst)
{
    unsigned int nr = online_cpus();
    unsigned int dst_cpu = current_cpu_id();
    unsigned int src_cpu = TASK_CPU_NONE;
    int32_t busiest = 1;
    struct rq *src;
    bool pulled = false;

    if (nr <= 1)
        return false;

    for (unsigned int i = 1; i < nr; ++i) {
        unsigned int cpu_id = (dst_cpu + i) % nr;
        int32_t load = atomic_read(&cpu_rq(cpu_id)->nr_runnable);

        if (load > busiest) {
            busiest = load;
            src_cpu = cpu_id;
        }
    }
    if (src_cpu == TASK_CPU_NONE)
        return false;

    src = cpu_rq(src_cpu);
    double_rq_lock(src, dst);
    if (atomic_read(&dst->nr_runnable) > 0 || task_need_resched(dst->curr)) {
        pulled = true;
    } else {
        int32_t src_load = atomic_read(&src->nr_runnable);

        if (src_load > 1) {
            unsigned int budget = (unsigned int)src_load / 2;
            uint64_t now = time_read();

            if (budget > SCHED_STEAL_MAX)
                budget = SCHED_STEAL_MAX;
            for (unsigned int moved = 0; moved < budget; ++moved) {
                struct task *task = sched_policy_steal(src);

                if (!task)
                    break;
                Assert(task != src->curr && task->state == TASK_RUNNABLE,
                       "invalid stolen task\n");
                atomic_dec(&src->nr_runnable);
                WRITE_ONCE(task->cpu_id, dst_cpu);
                sched_policy_enqueue(dst, task, now);
                atomic_inc(&dst->nr_runnable);
                pulled = true;
            }
            if (pulled)
                task_set_need_resched(dst->curr);
        }
    }
    double_rq_unlock(src, dst);
    return pulled;
}
#endif

__noreturn void sched_idle(void)
{
    struct rq *rq = this_rq();

#ifdef CONFIG_DEBUG_CONTEXT
    Assert(current == rq->idle && preempt_count() == INIT_PREEMPT_COUNT,
           "invalid idle entry\n");
#endif

    for (;;) {
        bool work;

        local_irq_disable();
        IFDEF(CONFIG_SMP, (void)cpu_handle_ipi());
        __spin_lock(&rq->lock);
        work = atomic_read(&rq->nr_runnable) > 0 || task_need_resched(rq->curr);
        __spin_unlock(&rq->lock);

#ifdef CONFIG_SMP
        if (!work)
            work = idle_balance(rq);
#endif

        if (work) {
            sched_switch();
            preempt_disable();
            continue;
        }
        tick_reprogram();
        arch_cpu_idle();
        local_irq_enable();
    }
}

DEFINE_SYSCALL(sched_getaffinity, pid_t, pid, unsigned int, len,
               unsigned long *, umask)
{
    unsigned long mask;

    static_assert(CONFIG_NR_CPUS <= BITS_PER_LONG,
                  "affinity mask requires CONFIG_NR_CPUS <= BITS_PER_LONG");

    if (len < sizeof(mask) || (len & (sizeof(mask) - 1)))
        return -EINVAL;

    if (pid != 0) {
        struct task *task __free(task_put) = pid_lookup_task(pid, PIDTYPE_TID);
        if (!task)
            return -ESRCH;
    }

    mask = nr_cpus >= BITS_PER_LONG ? ~0UL : ((1UL << nr_cpus) - 1);
    if (copy_to_user(umask, &mask, sizeof(mask)))
        return -EFAULT;
    return sizeof(mask);
}

DEFINE_SYSCALL(sched_yield)
{
    unsigned long flags;
    struct rq *rq;

    might_sleep();
    preempt_disable();
    rq = this_rq();
    flags = local_irq_save();
    __spin_lock(&rq->lock);
    sched_policy_yield(rq);
    __spin_unlock(&rq->lock);
    local_irq_restore(flags);
    preempt_enable();
    return 0;
}
