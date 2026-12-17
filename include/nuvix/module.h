#ifndef _NUVIX_MODULE_H
#define _NUVIX_MODULE_H

#include <nuvix/compiler.h>
#include <nuvix/macro.h>
#include <nuvix/assert.h>

#define PROC_INIT_ORDER 81

struct module_initcall {
    int (*init)(void);
    const char *name;
};

#define __MODULE_INIT(fn, order)                                               \
    static const struct module_initcall __module_##fn __used __aligned(        \
        ALIGNOF(struct module_initcall))                                       \
        __section(".init." #order "." #fn) = {                                 \
            .init = (fn),                                                      \
            .name = #fn,                                                       \
    }

#define MODULE_INIT(fn, order)                                                 \
    static_assert((order) >= 0 && (order) <= 999,                              \
                  "module initialization order must be in [0, 999]");          \
    __MODULE_INIT(fn, order)

#define MODULE_DRIVER_INIT(name, order)                                        \
    static __always_inline int name##_init(void)                               \
    {                                                                          \
        driver_register(&name##_driver.drv);                                   \
        return 0;                                                              \
    }                                                                          \
    MODULE_INIT(name##_init, order)

#define MODULE_FILESYSTEM_INIT(name, order)                                    \
    static __always_inline int name##_init(void)                               \
    {                                                                          \
        vfs_register(&name##_type);                                            \
        return 0;                                                              \
    }                                                                          \
    MODULE_INIT(name##_init, order)

#ifdef CONFIG_PROC_FS
#define PROC_FILE_INIT(fname, perm, fn)                                        \
    static int __proc_##fname##_init(void)                                     \
    {                                                                          \
        return procfs_create(#fname, (perm), NULL, (fn), NULL) ? 0 : -ENOMEM;  \
    }                                                                          \
    MODULE_INIT(__proc_##fname##_init, PROC_INIT_ORDER)
#else
#define PROC_FILE_INIT(fname, perm, show_fn) struct __proc_##fname##_unused
#endif

void module_init(void);

#endif /* _NUVIX_MODULE_H */
