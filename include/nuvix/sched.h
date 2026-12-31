#ifndef _NUVIX_SCHED_H
#define _NUVIX_SCHED_H

#include <nuvix/cpu.h>
#include <nuvix/irq.h>
#include <nuvix/task.h>
#include <nuvix/time.h>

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

bool sched_wake(struct task *task);

void sched_set_sleep(unsigned int state);

void sched_park(void);

void sched_finish_switch(struct task *prev);

static inline void task_acct_uexit(void)
{
    uint64_t now = time_read();

    WRITE_ONCE(current->utime, current->utime + (now - current->acct_stamp));
    current->acct_stamp = now;
}

static inline void task_acct_uenter(void)
{
    uint64_t now = time_read();

    WRITE_ONCE(current->stime, current->stime + (now - current->acct_stamp));
    current->acct_stamp = now;
}

static inline void task_acct_flush(void)
{
    unsigned long flags = local_irq_save();
    uint64_t now = time_read();

    WRITE_ONCE(current->stime, current->stime + (now - current->acct_stamp));
    current->acct_stamp = now;
    local_irq_restore(flags);
}

void sched_irq_exit(void);

#endif /* _NUVIX_SCHED_H */
