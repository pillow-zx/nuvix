#include <nuvix/ctypes.h>
#include <nuvix/printk.h>
#include <nuvix/dtb.h>
#include <nuvix/cpu.h>
#include <nuvix/memblock.h>
#include <nuvix/page.h>
#include <nuvix/assert.h>
#include <nuvix/pmap.h>
#include <nuvix/module.h>
#include <nuvix/sched.h>

__noreturn void start_kernel(unsigned long hart, paddr_t dtb_pa);

#define BOOTINFO(ret, name)                                                    \
    ({                                                                         \
        if (ret) {                                                             \
            pr_err("%s: initialization failed (%d)\n", #name, ret);            \
            goto halt;                                                         \
        }                                                                      \
        pr_info("%s: initialization success\n", #name);                        \
    })

__noreturn void start_kernel(unsigned long hart, paddr_t dtb_pa)
{
    int ret;

    ret = dtb_init(dtb_pa);
    BOOTINFO(ret, DTB);

    ret = cpu_init(hart);
    BOOTINFO(ret, CPU);

    ret = memblock_init();
    BOOTINFO(ret, memblock);

    ret = page_init();
    BOOTINFO(ret, page);

    ret = pmap_init();
    BOOTINFO(ret, pmap);

    module_init();
    sched_task();

halt:
    panic("Kernel has been halted...\n");
}

#undef BOOTINFO
