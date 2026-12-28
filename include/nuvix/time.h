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

#define UTIME_NOW             ((1L << 30) - 1)
#define UTIME_OMIT            ((1L << 30) - 2)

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

/**
 * Convert @p ms milliseconds to hardware timer ticks (rounded down).
 *
 * @return Tick count corresponding to @p ms.
 */
uint64_t time_ticks_from_ms(unsigned int ms);

/**
 * Read the current monotonic hardware time counter in ticks.
 *
 * @return Current hardware counter value.
 */
static __always_inline uint64_t time_read(void)
{
    return arch_read_time();
}

/**
 * Convert @p ticks to a timespec64 stored in @p ts (rounded down).
 */
void time_timespec_from_ticks(uint64_t ticks, struct timespec64 *ts);

/**
 * Convert @p ticks to a timeval stored in @p tv (rounded down).
 */
void time_timeval_from_ticks(uint64_t ticks, struct timeval *tv);

/**
 * Convert @p ticks to nanoseconds stored in @p ns (rounded down).
 *
 * @return 0 on success, or -EOVERFLOW if the result exceeds UINT64_MAX.
 */
int time_ns_from_ticks(uint64_t ticks, uint64_t *ns);

/**
 * Validate @p ts and convert it to hardware ticks stored in @p ticks
 * (rounded up).
 *
 * @return 0 on success, -EINVAL if @p ts is out of range, or -EOVERFLOW.
 */
int time_ticks_from_timespec(const struct timespec64 *ts, uint64_t *ticks);

/**
 * Convert @p ns nanoseconds to hardware ticks stored in @p ticks (rounded up).
 *
 * @return 0 on success, or -EOVERFLOW if the result exceeds UINT64_MAX.
 */
int time_ticks_from_ns(uint64_t ns, uint64_t *ticks);

/**
 * Sample CLOCK_MONOTONIC into @p ts.
 */
void time_get_monotonic(struct timespec64 *ts);

/**
 * Sample CLOCK_REALTIME into @p ts.
 *
 * @return 0 on success, -ENODEV if no RTC device is configured, or -EOVERFLOW.
 */
int time_get_realtime(struct timespec64 *ts);

/**
 * Update the CLOCK_REALTIME anchor to @p ts without writing to hardware RTC.
 *
 * @return 0 on success, -ENODEV if no RTC device is configured, -EINVAL if
 *         @p ts is out of range, or -EOVERFLOW.
 */
int time_set_realtime(const struct timespec64 *ts);

/**
 * Convert an absolute CLOCK_REALTIME timestamp @p ts into a hardware tick
 * deadline stored in @p ticks; timestamps before the anchor clamp to 0.
 *
 * @return 0 on success, -ENODEV if no RTC device is configured, -EINVAL if
 *         @p ts is out of range, or -EOVERFLOW.
 */
int time_realtime_to_ticks(const struct timespec64 *ts, uint64_t *ticks);

/**
 * Compute an absolute hardware tick deadline @p ns nanoseconds from now and
 * store it in @p deadline.
 *
 * @return 0 on success, or -EOVERFLOW.
 */
int time_deadline_from_ns(uint64_t ns, uint64_t *deadline);

#endif /* _NUVIX_TIME_H */
