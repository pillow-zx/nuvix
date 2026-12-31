#include <nuvix/tick.h>
#include <nuvix/cpu.h>
#include <nuvix/irq.h>
#include <nuvix/math.h>
#include <nuvix/sched.h>
#include <nuvix/time.h>
#include <nuvix/timer.h>
#include "../internal.h"

/*
 * Each CPU's single hardware timer comparator is shared between the software
 * timer queue and the scheduler; always program the earlier of the two.
 */
static inline uint64_t tick_next_deadline(void)
{
    uint64_t timer = timer_next_deadline();
    uint64_t sched = sched_next_deadline();

    return MIN(timer, sched);
}

long tick_cpu_init(void)
{
    struct cpu *cpu = this_cpu();

    cpu->next_tick = tick_next_deadline();
    return arch_set_timer(cpu->next_tick);
}

void tick_reprogram(void)
{
    unsigned long flags = local_irq_save();
    struct cpu *cpu = this_cpu();
    uint64_t deadline = tick_next_deadline();

    if (deadline != cpu->next_tick) {
        cpu->next_tick = deadline;
        (void)arch_set_timer(deadline);
    }
    local_irq_restore(flags);
}

void tick_handle(void)
{
    struct cpu *cpu = this_cpu();
    uint64_t now = time_read();
    uint64_t timer = timer_tick(now);
    uint64_t sched = sched_tick(now);

    cpu->next_tick = MIN(timer, sched);
    (void)arch_set_timer(cpu->next_tick);
}
