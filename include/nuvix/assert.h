#ifndef _NUVIX_ASSERT_H
#define _NUVIX_ASSERT_H

#include <nuvix/compiler.h>

#define static_assert(expr, msg) _Static_assert(expr, msg)

void __panic(const char *fmt, ...) __printf(1, 2) __noreturn;
void __warn(const char *fmt, ...) __printf(1, 2);

#define panic(format, ...)                                                     \
    __panic("%s:%u (%s): " format, __FILE__, (unsigned int)__LINE__,           \
            __func__, ##__VA_ARGS__)

/*
 * Do not use the Assert macro unless absolutely necessary;
 * in most cases, WARN should be used as a fallback instead.
 */
#define Assert(cond, format, ...)                                              \
    do {                                                                       \
        if (unlikely(!(cond)))                                                 \
            __panic("%s:%u (%s): assertion failed (%s): " format, __FILE__,    \
                    (unsigned int)__LINE__, __func__, #cond, ##__VA_ARGS__);   \
    } while (0)

#define WARN(cond, format, ...)                                                \
    ({                                                                         \
        int __warn_cond = !!(cond);                                            \
        if (unlikely(__warn_cond))                                             \
            __warn("%s:%u (%s): " format, __FILE__, (unsigned int)__LINE__,    \
                   __func__, ##__VA_ARGS__);                                   \
        __warn_cond;                                                           \
    })

#endif /* ifndef _NUVIX_ASSERT_H */
