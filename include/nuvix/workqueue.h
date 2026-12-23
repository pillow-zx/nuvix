#ifndef _NUVIX_WORKQUEUE_H
#define _NUVIX_WORKQUEUE_H

#include <nuvix/ctypes.h>
#include <nuvix/list.h>
#include <nuvix/timer.h>

struct work;
struct workqueue;

typedef void (*work_fn_t)(struct work *work);

struct work {
    struct list_head node;
    unsigned int flags;
    work_fn_t fn;
};

struct work_timeout {
    struct work work;
    struct timer timer;
    struct workqueue *wq;
};

#define DECLARE_WORK(name) struct work name
#define WORK_INITIALIZER(name, func)                                           \
    {.node = LIST_INIT_HEAD((name).node), .flags = 0, .fn = (func)}
#define DEFINE_WORK(name, func)                                                \
    DECLARE_WORK(name) = WORK_INITIALIZER(name, func)

#define DECLARE_WORK_TIMEOUT(name) struct work_timeout name
#define WORK_TIMEOUT_INITIALIZER(name, func)                                   \
    {.work = WORK_INITIALIZER((name).work, (func)),                            \
     .timer = TIMER_INITIALIZER((name).timer, workqueue_timeout_fn),           \
     .wq = NULL}
#define DEFINE_WORK_TIMEOUT(name, func)                                        \
    DECLARE_WORK_TIMEOUT(name) = WORK_TIMEOUT_INITIALIZER(name, func)

void workqueue_timeout_fn(struct timer *timer);

extern struct workqueue *syswq;

struct workqueue *workqueue_create(const char *name, unsigned int nr_workers);

void workqueue_init(struct work *work, work_fn_t fn);

void workqueue_enqueue(struct workqueue *wq, struct work *work);

void workqueue_cancel(struct workqueue *wq, struct work *work);

void workqueue_init_timeout(struct work_timeout *twork, work_fn_t fn);

void workqueue_enqueue_timeout(struct workqueue *wq, struct work_timeout *twork,
                               uint64_t delay);

void workqueue_requeue_timeout(struct workqueue *wq, struct work_timeout *twork,
                               uint64_t delay);

void workqueue_cancel_timeout(struct workqueue *wq, struct work_timeout *twork);

#endif
