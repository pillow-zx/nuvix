#include <nuvix/module.h>
#include <nuvix/assert.h>
#include <nuvix/printk.h>
#include "internal.h"

extern const struct module_initcall __early_init_start[], __early_init_end[];
extern const struct module_initcall __module_init_start[], __module_init_end[];

static void run_initcalls(const struct module_initcall *entry,
                          const struct module_initcall *end)
{
    for (; entry < end; ++entry) {
        int ret = entry->init();

        if (ret)
            panic("%s: initialization failed (%d)\n", entry->name, ret);
        pr_info("%s: initialization success\n", entry->name);
    }
}

void early_init(void)
{
    run_initcalls(__early_init_start, __early_init_end);
}

void module_init(void)
{
    run_initcalls(__module_init_start, __module_init_end);
}
