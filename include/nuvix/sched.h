#ifndef _NUVIX_SCHED_H
#define _NUVIX_SCHED_H

#include <nuvix/cpu.h>
#include <nuvix/task.h>

#ifdef CONFIG_DEBUG_CONTEXT
bool sched_is_idle(void);
#endif

/* Ordinary sleepable thread context; diagnostic only. */
#define might_sleep()                                                          \
    do {                                                                       \
        IFDEF(CONFIG_DEBUG_CONTEXT,                                            \
              Assert(preemptible() && !cpus[current_cpu_id()].irq_depth &&     \
                         !sched_is_idle(),                                     \
                     "invalid sleep context\n"));                              \
    } while (0)

/* Boot-only, once after cpu_init() and tick_init(), before concurrent rq use. */
void sched_init(void);

#ifdef CONFIG_PROC_FS
void sched_stats(uint64_t *switches, unsigned int *runnable);
#endif

/*
 * Boot-only registration of a prepared NEW kernel task. Takes a permanent
 * scheduler reference.
 */
void sched_init_idle(unsigned int cpu_id, struct task *idle);

/*
 * The selected CPUs must all be ready and the online set frozen. The caller
 * owns a fully prepared NEW task; publication takes a scheduler reference.
 * Current must be bound before locking. Publication and wakeup mark an idle
 * current for rescheduling and notify remote idle CPUs after unlocking.
 */
void sched_publish(struct task *task);

bool sched_wake(struct task *task);

bool sched_wake_interruptible(struct task *task);

bool sched_wake_signal(struct task *task, int sig);

void sched_wake_group_exit(struct task *task);

void sched_wake_stop(struct task *task);

bool sched_resume(struct task *task);

void sched_stop_unlock(void);

void sched_set_sleep(unsigned int state);

/*
 * Caller hands over exactly one scheduler-owned preempt-disable level, with
 * no ordinary spinlock held or hard IRQ context. Saves/restores local IRQs and
 * consumes that level on return. rotate requests yield.
 */
void sched_switch(bool rotate);

/*
 * Last switch after exit cleanup. Ordinary current, IRQs enabled, no caller
 * locks, exactly one scheduler-owned preempt-disable level; never returns.
 */
__noreturn void sched_exit(void);

/*
 * Wait commit: no caller locks, IRQs enabled, exactly one wait-owned
 * preempt-disable level. Rechecks state under rq.lock; consumes the level and
 * restores ordinary preemption on return.
 */
void sched_park(void);

void sched_finish_switch(struct task *prev);

uint64_t sched_next_deadline(void);
uint64_t sched_tick(uint64_t now);
void sched_irq_exit(void);
/* Initial per-CPU idle context, with the boot preempt-disable level retained. */
__noreturn void sched_task(void);

#endif /* _NUVIX_SCHED_H */
