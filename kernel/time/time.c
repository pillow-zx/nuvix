#include <nuvix/time.h>
#include <nuvix/dtb.h>
#include <nuvix/errno.h>
#include <nuvix/math.h>
#include <nuvix/module.h>
#include <nuvix/printk.h>
#include <nuvix/procfs.h>
#include <nuvix/rtc.h>
#include <nuvix/spinlock.h>
#include <nuvix/syscall.h>
#include <nuvix/uaccess.h>
#include <asm/trap.h>

static uint32_t timebase_frequency;
static uint32_t tick_to_ns_mult;
static uint32_t tick_to_ns_shift;
static uint32_t ns_to_tick_mult;
static uint32_t ns_to_tick_shift;

/*
 * CLOCK_REALTIME anchor: wall-clock time is derived from
 * rt_base_ns + ns(time_read() - rt_base_ticks). All reads and updates of
 * rt_base_ns and rt_base_ticks must hold rt_lock with IRQs saved so concurrent
 * clock_settime() cannot expose a torn pair.
 */
IFDEF(CONFIG_RTC_DEVICE, static DEFINE_SPINLOCK(rt_lock));
IFDEF(CONFIG_RTC_DEVICE, static uint64_t rt_base_ns);
IFDEF(CONFIG_RTC_DEVICE, static uint64_t rt_base_ticks);

/*
 * Compute a fixed-point scaling pair (mult, shift) such that:
 *     (value * mult) >> shift  ~=  value * (to / from)
 *
 * What & why:
 *   Converting between hardware counter ticks and nanoseconds on every clock
 *   read or timer arm would otherwise require 64-bit/128-bit division, which
 *   is expensive on RISC-V. Precomputing mult = (to << shift) / from once at
 *   boot turns runtime conversion into a single widen-multiply and shift.
 *
 * How:
 *   Pick the largest shift in [32, 1] (falling back to 0) for which mult fits
 *   in uint32_t, maximizing fractional precision while keeping (u64 * u32)
 *   well within 128-bit arithmetic.
 *
 * Rounding direction (round_up):
 *   - tick -> ns uses round_up=false (floor) so CLOCK_MONOTONIC never jumps
 *     ahead of real elapsed time or appears to go backwards.
 *   - ns -> tick uses round_up=true (ceil, paired with shift bias in
 *     time_ticks_from_ns()) so sleeps and timers never expire early.
 */
static void calc_mult_shift(uint32_t from, uint32_t to, bool round_up,
                            uint32_t *mult, uint32_t *shift)
{
    for (uint32_t s = 32; s > 0; --s) {
        uint64_t num = (uint64_t)to << s;
        uint64_t tmp = num / from + (round_up && (num % from != 0));

        if (tmp <= UINT32_MAX) {
            *mult = (uint32_t)tmp;
            *shift = s;
            return;
        }
    }
    *mult = to / from + (round_up && (to % from != 0));
    *shift = 0;
}

uint64_t time_ticks_from_ms(unsigned int ms)
{
    return (uint64_t)timebase_frequency * ms / MSEC_PER_SEC;
}

int time_ns_from_ticks(uint64_t ticks, uint64_t *ns)
{
    unsigned __int128 res =
        ((unsigned __int128)ticks * tick_to_ns_mult) >> tick_to_ns_shift;

    if (res > UINT64_MAX)
        return -EOVERFLOW;
    *ns = (uint64_t)res;
    return 0;
}

void time_timespec_from_ticks(uint64_t ticks, struct timespec64 *ts)
{
    uint64_t ns;

    if (!time_ns_from_ticks(ticks, &ns)) {
        ts->tv_sec = ns / NSEC_PER_SEC;
        ts->tv_nsec = ns % NSEC_PER_SEC;
        return;
    }
    ts->tv_sec = ticks / timebase_frequency;
    ts->tv_nsec =
        ((unsigned __int128)(ticks % timebase_frequency) * tick_to_ns_mult) >>
        tick_to_ns_shift;
}

void time_timeval_from_ticks(uint64_t ticks, struct timeval *tv)
{
    struct timespec64 ts;

    time_timespec_from_ticks(ticks, &ts);
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / (int64_t)NSEC_PER_USEC;
}

int time_ticks_from_ns(uint64_t ns, uint64_t *ticks)
{
    unsigned __int128 bias =
        ns ? ((unsigned __int128)1 << ns_to_tick_shift) - 1 : 0;
    unsigned __int128 res =
        ((unsigned __int128)ns * ns_to_tick_mult + bias) >> ns_to_tick_shift;

    if (res > UINT64_MAX)
        return -EOVERFLOW;
    *ticks = (uint64_t)res;
    return 0;
}

static int ticks_from_timespec(const struct timespec64 *ts, uint64_t *ticks)
{
    uint64_t value, fraction;
    int ret;

    if (check_mul_overflow((uint64_t)ts->tv_sec, (uint64_t)timebase_frequency,
                           &value))
        return -EOVERFLOW;
    ret = time_ticks_from_ns((uint64_t)ts->tv_nsec, &fraction);
    if (ret)
        return ret;
    if (check_add_overflow(value, fraction, &value))
        return -EOVERFLOW;
    *ticks = value;
    return 0;
}

int time_ticks_from_timespec(const struct timespec64 *ts, uint64_t *ticks)
{
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 ||
        ts->tv_nsec >= (int64_t)NSEC_PER_SEC)
        return -EINVAL;
    return ticks_from_timespec(ts, ticks);
}

void time_get_monotonic(struct timespec64 *ts)
{
    time_timespec_from_ticks(time_read(), ts);
}

int time_deadline_from_ns(uint64_t ns, uint64_t *deadline)
{
    uint64_t now = time_read();
    uint64_t ticks;
    int ret = time_ticks_from_ns(ns, &ticks);

    if (ret)
        return ret;
    if (check_add_overflow(now, ticks, deadline))
        return -EOVERFLOW;
    return 0;
}

#ifdef CONFIG_RTC_DEVICE
int time_get_realtime(struct timespec64 *ts)
{
    uint64_t base_ns, base_ticks, now, elapsed_ns, ns;
    unsigned long flags;
    int ret;

    spin_lock_irqsave(&rt_lock, flags);
    base_ns = rt_base_ns;
    base_ticks = rt_base_ticks;
    now = time_read();
    spin_unlock_irqrestore(&rt_lock, flags);

    ret = time_ns_from_ticks(now - base_ticks, &elapsed_ns);
    if (ret)
        return ret;
    if (check_add_overflow(base_ns, elapsed_ns, &ns))
        return -EOVERFLOW;
    ts->tv_sec = ns / NSEC_PER_SEC;
    ts->tv_nsec = ns % NSEC_PER_SEC;
    return 0;
}

int time_set_realtime(const struct timespec64 *ts)
{
    uint64_t sec_ns, ns;
    unsigned long flags;

    if (ts->tv_sec < 0 || ts->tv_nsec < 0 ||
        ts->tv_nsec >= (int64_t)NSEC_PER_SEC)
        return -EINVAL;
    if (check_mul_overflow((uint64_t)ts->tv_sec, (uint64_t)NSEC_PER_SEC,
                           &sec_ns) ||
        check_add_overflow(sec_ns, (uint64_t)ts->tv_nsec, &ns))
        return -EOVERFLOW;

    spin_lock_irqsave(&rt_lock, flags);
    rt_base_ns = ns;
    rt_base_ticks = time_read();
    spin_unlock_irqrestore(&rt_lock, flags);
    return 0;
}

int time_realtime_to_ticks(const struct timespec64 *ts, uint64_t *ticks)
{
    struct timespec64 elapsed;
    uint64_t base_ns, base_ticks, delta;
    unsigned long flags;
    int ret;

    if (ts->tv_sec < 0 || ts->tv_nsec < 0 ||
        ts->tv_nsec >= (int64_t)NSEC_PER_SEC)
        return -EINVAL;

    spin_lock_irqsave(&rt_lock, flags);
    base_ns = rt_base_ns;
    base_ticks = rt_base_ticks;
    spin_unlock_irqrestore(&rt_lock, flags);

    elapsed.tv_sec = ts->tv_sec - (int64_t)(base_ns / NSEC_PER_SEC);
    elapsed.tv_nsec = ts->tv_nsec - (int64_t)(base_ns % NSEC_PER_SEC);
    if (elapsed.tv_nsec < 0) {
        --elapsed.tv_sec;
        elapsed.tv_nsec += (int64_t)NSEC_PER_SEC;
    }
    if (elapsed.tv_sec < 0) {
        *ticks = 0;
        return 0;
    }
    ret = ticks_from_timespec(&elapsed, &delta);
    if (ret)
        return ret;
    if (check_add_overflow(base_ticks, delta, &delta))
        return -EOVERFLOW;
    *ticks = delta;
    return 0;
}

static int realtime_init(void)
{
    int ret = rtc_read_ns(&rt_base_ns);

    if (ret)
        return ret;
    rt_base_ticks = time_read();
    return 0;
}
MODULE_INIT(realtime_init, MODULE_ORDER_REALTIME);
#else
int time_get_realtime(struct timespec64 *ts)
{
    (void)ts;
    return -ENODEV;
}

int time_set_realtime(const struct timespec64 *ts)
{
    (void)ts;
    return -ENODEV;
}

int time_realtime_to_ticks(const struct timespec64 *ts, uint64_t *ticks)
{
    (void)ts;
    (void)ticks;
    return -ENODEV;
}
#endif

DEFINE_SYSCALL(clock_settime, int, clock_id, const struct timespec64 *, uts)
{
    struct timespec64 ts;

    if (clock_id != CLOCK_REALTIME)
        return -EINVAL;
    if (copy_from_user(&ts, uts, sizeof(ts)))
        return -EFAULT;
    return time_set_realtime(&ts);
}

DEFINE_SYSCALL(clock_gettime, int, clock_id, struct timespec64 *, result)
{
    struct timespec64 ts;
    int ret;

    switch (clock_id) {
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
        time_get_monotonic(&ts);
        break;
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:
        ret = time_get_realtime(&ts);
        if (ret)
            return ret;
        break;
    default:
        return -EINVAL;
    }
    if (copy_to_user(result, &ts, sizeof(ts)))
        return -EFAULT;
    return 0;
}

static int time_init(void)
{
    int ret = dtb_get_u32("/cpus", "timebase-frequency", &timebase_frequency);

    if (ret)
        return ret;
    if (timebase_frequency < MSEC_PER_SEC)
        return -EINVAL;
    calc_mult_shift(timebase_frequency, NSEC_PER_SEC, false, &tick_to_ns_mult,
                    &tick_to_ns_shift);
    calc_mult_shift(NSEC_PER_SEC, timebase_frequency, true, &ns_to_tick_mult,
                    &ns_to_tick_shift);
    pr_info("clock: timebase=%u Hz\n", timebase_frequency);
    return 0;
}
EARLY_INIT(time_init, EARLY_ORDER_TIME);

#ifdef CONFIG_PROC_FS
static int uptime_show(struct procfs_buf *buf, void *data)
{
    struct timespec64 ts;
    unsigned long cs;

    (void)data;
    time_get_monotonic(&ts);
    cs = (unsigned long)(ts.tv_nsec / (NSEC_PER_SEC / 100));
    procfs_printf(buf, "%lld.%c%c 0.00\n", (long long)ts.tv_sec,
                  (char)('0' + cs / 10), (char)('0' + cs % 10));
    return 0;
}

PROCFS_FILE("uptime", 0444, uptime_show);
#endif
