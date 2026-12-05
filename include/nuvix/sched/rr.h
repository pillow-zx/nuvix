#ifndef _NUVIX_SCHED_RR_H
#define _NUVIX_SCHED_RR_H

#include <nuvix/ctypes.h>
#include <nuvix/list.h>

/** Per-task Round-Robin scheduling state embedded in struct task. */
struct sched_node {
    struct list_head link; /**< Node in sched_rq::list when queued; empty otherwise. */
};

/** Per-CPU Round-Robin runqueue state embedded in struct rq. */
struct sched_rq {
    struct list_head list; /**< FIFO queue of waiting tasks (excludes curr and idle). */
    uint64_t deadline;     /**< Tick deadline when rq->curr's time slice expires. */
};

#endif /* _NUVIX_SCHED_RR_H */
