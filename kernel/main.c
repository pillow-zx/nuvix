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
#include <nuvix/execve.h>
#include <nuvix/tty.h>
#include <nuvix/mount.h>

__noreturn void start_kernel(unsigned long hart, paddr_t dtb_pa);

#define BOOTINFO(ret, name)                                                    \
    ({                                                                         \
        if (ret) {                                                             \
            pr_err("%s: initialization failed (%d)\n", #name, ret);            \
            goto halt;                                                         \
        }                                                                      \
        pr_info("%s: initialization success\n", #name);                        \
    })

static int kernel_init(void *args)
{
    const char *const argv[] = {"sbin/init", NULL};
    const char *const envp[] = {NULL};
    int ret;

    (void)args;
    module_init();

    ret = tty_init();
    if (ret)
        panic("TTY initialization failed (%d)\n", ret);

    ret = smp_init();
    if (ret)
        panic("SMP initialization failed (%d)\n", ret);

    ret = vfs_mount();
    if (ret)
        panic("filesystem mount failed (%d)\n", ret);

    ret = init_execve("/sbin/init", argv, envp);
    if (ret)
        panic("sbin/init load failed (%d)\n", ret);
    return 0;
}

__noreturn void start_kernel(unsigned long hart, paddr_t pa)
{
    int ret;

    ret = dtb_init(pa);
    BOOTINFO(ret, DTB);

    ret = cpu_init(hart);
    BOOTINFO(ret, CPU);

    ret = memblock_init();
    BOOTINFO(ret, memblock);

    ret = page_init();
    BOOTINFO(ret, page);

    ret = pmap_init();
    BOOTINFO(ret, pmap);

    early_init();
    sched_init();

    ret = cpu_local_init();
    BOOTINFO(ret, cpu_local_init);

    ret = ktask_start(kernel_init, NULL);
    BOOTINFO(ret, kernel_init);

    sched_idle();

halt:
    panic("Kernel has been halted...\n");
}

#undef BOOTINFO
