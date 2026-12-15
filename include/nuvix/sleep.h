#ifndef _NUVIX_SLEEP_H
#define _NUVIX_SLEEP_H

#include <nuvix/ctypes.h>

/**
 * Sleep interruptibly until the monotonic hardware counter reaches @p deadline.
 *
 * @return 0 if @p deadline was reached, or -EINTR if interrupted by a signal.
 */
int sleep_until(uint64_t deadline);

/**
 * Sleep interruptibly for at least @p ns nanoseconds.
 *
 * @return 0 on completion, -EINTR if interrupted, or -EOVERFLOW.
 */
int sleep_ns(uint64_t ns);

#endif /* _NUVIX_SLEEP_H */
