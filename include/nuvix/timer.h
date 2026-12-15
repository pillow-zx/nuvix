#ifndef _NUVIX_TIMER_H
#define _NUVIX_TIMER_H

#include <nuvix/rbtree.h>

enum timer_state {
    TIMER_IDLE,
    TIMER_QUEUED,
    TIMER_RUNNING,
    TIMER_REARM,
    TIMER_DRAINING,
};

struct timer {
    struct rb_node node;
    unsigned int cpu_id;
    void (*callback)(struct timer *timer);
    uint64_t deadline;
    uint64_t sequence;
    enum timer_state state;
};

void timer_init(struct timer *timer, unsigned int cpu_id,
                void (*callback)(struct timer *timer));

void timer_start(struct timer *timer, uint64_t deadline);
void timer_rearm(struct timer *timer, uint64_t deadline);
uint64_t timer_remaining(struct timer *timer, uint64_t now);
int timer_cancel(struct timer *timer);
void timer_cancel_sync(struct timer *timer);

uint64_t timer_next_deadline(void);
uint64_t timer_tick(uint64_t now);

#endif /* _NUVIX_TIMER_H */
