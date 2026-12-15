#ifndef _NUVIX_TIME_H
#define _NUVIX_TIME_H

#include <nuvix/ctypes.h>
#include <asm/time.h>

#define MSEC_PER_SEC          1000UL
#define USEC_PER_SEC          1000000UL
#define NSEC_PER_USEC         1000UL
#define NSEC_PER_SEC          1000000000UL

#define ITIMER_REAL           0
#define ITIMER_VIRTUAL        1
#define ITIMER_PROF           2

#define CLOCK_REALTIME        0
#define CLOCK_MONOTONIC       1
#define CLOCK_MONOTONIC_RAW   4
#define CLOCK_REALTIME_COARSE 5

#define TIMER_ABSTIME         1

struct timespec64 {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct itimerval {
    struct timeval it_interval;
    struct timeval it_value;
};

uint64_t time_ticks_from_ms(unsigned int ms);

static __always_inline uint64_t time_read(void)
{
    return arch_read_time();
}

void time_timespec_from_ticks(uint64_t ticks, struct timespec64 *ts);
void time_timeval_from_ticks(uint64_t ticks, struct timeval *tv);
int time_ns_from_ticks(uint64_t ticks, uint64_t *ns);
int time_ticks_from_timespec(const struct timespec64 *ts, uint64_t *ticks);
int time_ticks_from_ns(uint64_t ns, uint64_t *ticks);

void time_get_monotonic(struct timespec64 *ts);
int time_get_realtime(struct timespec64 *ts);
int time_set_realtime(const struct timespec64 *ts);
int time_realtime_to_ticks(const struct timespec64 *ts, uint64_t *ticks);
int time_deadline_from_ns(uint64_t ns, uint64_t *deadline);

#endif /* _NUVIX_TIME_H */
