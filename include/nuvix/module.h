#ifndef _NUVIX_MODULE_H
#define _NUVIX_MODULE_H

#include <nuvix/compiler.h>
#include <nuvix/macro.h>
#include <nuvix/assert.h>

#define EARLY_ORDER_BUDDY       10
#define EARLY_ORDER_SLUB        20
#define EARLY_ORDER_MM          30
#define EARLY_ORDER_ARCH        30
#define EARLY_ORDER_IRQ         40
#define EARLY_ORDER_TIME        50
#define EARLY_ORDER_TIMER       60

#define MODULE_ORDER_WORKQUEUE  10
#define MODULE_ORDER_MAPPING    20
#define MODULE_ORDER_FUTEX      30
#define MODULE_ORDER_FILESYSTEM 40
#define MODULE_ORDER_PROC_ENTRY 41
#define MODULE_ORDER_PLATFORM   50
#define MODULE_ORDER_VIRTIO     51
#define MODULE_ORDER_RTC        52
#define MODULE_ORDER_REALTIME   53
#define MODULE_ORDER_DRIVER     60
#define MODULE_ORDER_DEVICE     70
#define MODULE_ORDER_LATE       80

struct module_initcall {
    int (*init)(void);
    const char *name;
};

#define __INITCALL(section, fn, order)                                         \
    static_assert((order) >= 0 && (order) <= 999,                              \
                  "module initialization order must be in [0, 999]");          \
    static const struct module_initcall __module_##fn __used __aligned(        \
        ALIGNOF(struct module_initcall)) __section(section #order "." #fn) = { \
        .init = (fn),                                                          \
        .name = #fn,                                                           \
    }

#define EARLY_INIT(fn, order)  __INITCALL(".early_init.", fn, order)
#define MODULE_INIT(fn, order) __INITCALL(".init.", fn, order)

#define MODULE_DRIVER_INIT(name)                                               \
    static __always_inline int name##_init(void)                               \
    {                                                                          \
        driver_register(&name##_driver.drv);                                   \
        return 0;                                                              \
    }                                                                          \
    MODULE_INIT(name##_init, MODULE_ORDER_DRIVER)

#define MODULE_FILESYSTEM_INIT(name)                                           \
    static __always_inline int name##_init(void)                               \
    {                                                                          \
        vfs_register(&name##_type);                                            \
        return 0;                                                              \
    }                                                                          \
    MODULE_INIT(name##_init, MODULE_ORDER_FILESYSTEM)

#ifdef CONFIG_PROC_FS
#define PROC_FILE_INIT(fname, perm, fn)                                        \
    static int __proc_##fname##_init(void)                                     \
    {                                                                          \
        return procfs_create(#fname, (perm), NULL, (fn), NULL) ? 0 : -ENOMEM;  \
    }                                                                          \
    MODULE_INIT(__proc_##fname##_init, MODULE_ORDER_PROC_ENTRY)
#else
#define PROC_FILE_INIT(fname, perm, show_fn) struct __proc_##fname##_unused
#endif

#endif /* _NUVIX_MODULE_H */
